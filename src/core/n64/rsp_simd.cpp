#include "n64/rsp_simd.hpp"

#if EZY_N64_RSP_SIMD
#include <algorithm>
#include <cstring>
#include <smmintrin.h>
#include <utility>

#include "n64/rsp_vector.hpp"

#ifdef _MSC_VER
#pragma warning(disable : 4127 4702)  // the operation is a template argument on purpose
#endif

namespace ezy::n64 {

namespace {

enum VectorOp : unsigned {
    VMULF = 0x00, VMULU, VRNDP, VMULQ, VMUDL, VMUDM, VMUDN, VMUDH,
    VMACF, VMACU, VRNDN, VMACQ, VMADL, VMADM, VMADN, VMADH,
    VADD = 0x10, VSUB, VABS = 0x13, VADDC, VSUBC, VSAR = 0x1D,
    VLT = 0x20, VEQ, VNE, VGE, VCL, VCH, VCR, VMRG,
    VAND, VNAND, VOR, VNOR, VXOR, VNXOR,
    VRCP = 0x30, VRCPL, VRCPH, VMOV, VRSQ, VRSQL, VRSQH, VNOP, VNULL = 0x3F,
};

constexpr unsigned select_lane(unsigned element, unsigned lane) {
    if (element < 2) return lane;
    if (element < 4) return (lane & 6) | (element & 1);
    if (element < 8) return (lane & 4) | (element & 3);
    return element & 7;
}

struct alignas(16) Shuffle { std::array<std::uint8_t, 16> bytes; };
constexpr auto kSelect = [] {
    std::array<Shuffle, 16> table{};
    for (unsigned element = 0; element < 16; ++element) {
        for (unsigned lane = 0; lane < 8; ++lane) {
            const unsigned from = select_lane(element, lane);
            table[element].bytes[2 * lane] = static_cast<std::uint8_t>(2 * from);
            table[element].bytes[2 * lane + 1] = static_cast<std::uint8_t>(2 * from + 1);
        }
    }
    return table;
}();

__m128i get(const RspSimd::Vector& v) { return _mm_load_si128(reinterpret_cast<const __m128i*>(v.data())); }
void set(RspSimd::Vector& v, __m128i x) { _mm_store_si128(reinterpret_cast<__m128i*>(v.data()), x); }
__m128i zero() { return _mm_setzero_si128(); }
__m128i ones() { return _mm_set1_epi32(-1); }
__m128i invert(__m128i a) { return _mm_xor_si128(a, ones()); }
__m128i below(__m128i a, __m128i b) { return invert(_mm_cmpeq_epi16(_mm_max_epu16(a, b), a)); }  // unsigned a < b
__m128i sign(__m128i a) { return _mm_srai_epi16(a, 15); }
__m128i pick(__m128i mask, __m128i yes, __m128i no) { return _mm_blendv_epi8(no, yes, mask); }
// The signed 32-bit number of two halves, clamped to 16 bits.
__m128i clamp_signed(__m128i high, __m128i low) {
    return _mm_packs_epi32(_mm_unpacklo_epi16(low, high), _mm_unpackhi_epi16(low, high));
}

unsigned bits(const RspSimd::Vector& mask) { return static_cast<unsigned>(_mm_movemask_epi8(_mm_packs_epi16(get(mask), zero()))); }
void set_bits(RspSimd::Vector& mask, unsigned value) {
    for (unsigned lane = 0; lane < 8; ++lane) mask[lane] = (value >> lane) & 1 ? 0xFFFF : 0;
}

std::uint8_t byte(const RspSimd::Vector& vector, unsigned index) {
    return static_cast<std::uint8_t>(vector[(index & 15) / 2] >> ((index & 1) ? 0 : 8));
}
void set_byte(RspSimd::Vector& vector, unsigned index, std::uint8_t value) {
    auto& lane = vector[(index & 15) / 2];
    const unsigned shift = (index & 1) ? 0 : 8;
    lane = static_cast<std::uint16_t>((lane & ~(0xFFU << shift)) | (std::uint32_t{value} << shift));
}

}  // namespace

struct RspSimd::Ops {
    static void nothing(RspSimd&, std::uint32_t) noexcept {}

    static void vsar(RspSimd& s, std::uint32_t word) noexcept {
        const unsigned element = (word >> 21) & 15;
        auto& dest = s.registers_[(word >> 6) & 31];
        set(dest, element == 8 ? get(s.high_) : element == 9 ? get(s.middle_) : element == 10 ? get(s.low_) : zero());
    }

    template <unsigned op>
    static void divide(RspSimd& s, std::uint32_t word) noexcept {
        const unsigned element = (word >> 21) & 15, lane = (word >> 11) & 7;
        const Vector& vt = s.registers_[(word >> 16) & 31];
        auto& dest = s.registers_[(word >> 6) & 31];
        const std::uint16_t input = vt[element & 7];
        const __m128i selected = _mm_shuffle_epi8(get(vt), _mm_load_si128(reinterpret_cast<const __m128i*>(&kSelect[element])));
        set(s.low_, selected);
        if constexpr (op == VMOV) dest[lane] = s.low_[lane];
        else s.divide(op, dest, lane, input);
    }

    // What few games use, one lane at a time.
    template <unsigned op>
    static std::uint16_t multiply_lane(std::int64_t& acc, unsigned source, std::uint16_t lhs, std::uint16_t rhs) {
        const auto signed48 = [](std::int64_t v) { return static_cast<std::int64_t>(static_cast<std::uint64_t>(v) << 16) >> 16; };
        const auto clamp = [](std::int64_t v) { return static_cast<std::uint16_t>(std::clamp<std::int64_t>(v, -32768, 32767)); };
        const std::int64_t a = static_cast<std::int16_t>(lhs), b = static_cast<std::int16_t>(rhs);
        if constexpr (op == VRNDP || op == VRNDN) {
            const auto addend = (source & 1) ? b * 65536 : b;
            if ((acc < 0) == (op == VRNDN)) acc = signed48(acc + addend);
            return clamp(acc >> 16);
        } else if constexpr (op == VMULQ) {
            auto product = a * b;
            if (product < 0) product += 31;
            acc = product * 65536;
            return clamp(product >> 1) & 0xFFF0;
        } else {  // VMACQ
            auto product = acc >> 16;
            if (!(product & 32)) {
                if (product < 0) product += 32;
                else if (product >= 32) product -= 32;
            }
            acc = signed48(product * 65536 + (acc & 0xFFFF));
            return clamp(product >> 1) & 0xFFF0;
        }
    }

    template <unsigned op>
    static __m128i multiply(RspSimd& s, unsigned source, __m128i a, __m128i b) {
        if constexpr (op == VRNDP || op == VRNDN || op == VMULQ || op == VMACQ) {
            alignas(16) Vector lhs, rhs, result;
            set(lhs, a), set(rhs, b);
            for (unsigned lane = 0; lane < 8; ++lane) {
                std::int64_t acc = s.accumulator(lane);
                result[lane] = multiply_lane<op>(acc, source, lhs[lane], rhs[lane]);
                s.set_accumulator(lane, acc);
            }
            return get(result);
        }
        // The product as 48 bits.
        __m128i low, middle, high;
        if constexpr (op == VMUDL || op == VMADL) {
            low = _mm_mulhi_epu16(a, b), middle = high = zero();
        } else if constexpr (op == VMUDM || op == VMADM) {
            low = _mm_mullo_epi16(a, b);
            middle = _mm_sub_epi16(_mm_mulhi_epu16(a, b), _mm_and_si128(sign(a), b));
            high = sign(middle);
        } else if constexpr (op == VMUDN || op == VMADN) {
            low = _mm_mullo_epi16(a, b);
            middle = _mm_sub_epi16(_mm_mulhi_epu16(a, b), _mm_and_si128(sign(b), a));
            high = sign(middle);
        } else if constexpr (op == VMUDH || op == VMADH) {
            low = zero(), middle = _mm_mullo_epi16(a, b), high = _mm_mulhi_epi16(a, b);
        } else {  // twice the signed product
            const __m128i product_low = _mm_mullo_epi16(a, b), product_high = _mm_mulhi_epi16(a, b);
            low = _mm_slli_epi16(product_low, 1);
            middle = _mm_or_si128(_mm_slli_epi16(product_high, 1), _mm_srli_epi16(product_low, 15));
            high = sign(product_high);
        }
        if constexpr (op == VMULF || op == VMULU) {  // rounded
            const __m128i carry = sign(low);
            low = _mm_xor_si128(low, _mm_set1_epi16(-32768));
            middle = _mm_sub_epi16(middle, carry);
            high = _mm_sub_epi16(high, _mm_and_si128(carry, _mm_cmpeq_epi16(middle, zero())));
        } else if constexpr (op >= VMACF) {  // accumulated
            const __m128i sum_low = _mm_add_epi16(get(s.low_), low);
            const __m128i carry = below(sum_low, low);
            const __m128i partial = _mm_add_epi16(get(s.middle_), middle);
            const __m128i carry2 = below(partial, middle);
            const __m128i sum_middle = _mm_sub_epi16(partial, carry);
            const __m128i carry3 = _mm_and_si128(carry, _mm_cmpeq_epi16(sum_middle, zero()));
            high = _mm_sub_epi16(_mm_sub_epi16(_mm_add_epi16(get(s.high_), high), carry2), carry3);
            low = sum_low, middle = sum_middle;
        }
        set(s.low_, low), set(s.middle_, middle), set(s.high_, high);
        if constexpr (op == VMUDL || op == VMUDN) return low;
        if constexpr (op == VMUDM) return middle;
        if constexpr (op == VMADL || op == VMADN) {  // the low half, or 0 or FFFF past the ends
            const __m128i fits = _mm_cmpeq_epi16(high, sign(middle));
            return pick(fits, low, invert(sign(high)));
        }
        if constexpr (op == VMULU || op == VMACU) {
            const __m128i negative = sign(high);
            const __m128i over = _mm_or_si128(sign(middle), invert(_mm_cmpeq_epi16(high, zero())));
            return _mm_andnot_si128(negative, _mm_or_si128(middle, over));
        }
        return clamp_signed(high, middle);
    }

    template <unsigned op>
    static __m128i alu(RspSimd& s, __m128i a, __m128i b) {
        __m128i result, low;
        if constexpr (op == VADD) {
            const __m128i carry = get(s.carry_);
            low = _mm_sub_epi16(_mm_add_epi16(a, b), carry);
            result = _mm_adds_epi16(_mm_subs_epi16(_mm_min_epi16(a, b), carry), _mm_max_epi16(a, b));
        } else if constexpr (op == VSUB) {
            const __m128i carry = get(s.carry_);
            const __m128i wrapped = _mm_sub_epi16(b, carry), saturated = _mm_subs_epi16(b, carry);
            low = _mm_sub_epi16(a, wrapped);
            result = _mm_adds_epi16(_mm_subs_epi16(a, saturated), _mm_cmpgt_epi16(saturated, wrapped));
        } else if constexpr (op == VABS) {
            const __m128i negative = sign(a);
            const __m128i flipped = _mm_andnot_si128(_mm_cmpeq_epi16(a, zero()), _mm_xor_si128(b, negative));
            low = _mm_sub_epi16(flipped, negative);
            result = _mm_subs_epi16(flipped, negative);
        } else if constexpr (op == VADDC) {
            result = low = _mm_add_epi16(a, b);
            set(s.carry_, below(low, a)), set(s.unequal_, zero());
        } else if constexpr (op == VSUBC) {
            result = low = _mm_sub_epi16(a, b);
            set(s.carry_, below(a, b)), set(s.unequal_, invert(_mm_cmpeq_epi16(a, b)));
        } else if constexpr (op >= VLT && op <= VGE) {
            const __m128i equal = _mm_cmpeq_epi16(a, b), unequal = get(s.unequal_);
            const __m128i both = _mm_and_si128(get(s.carry_), unequal);
            __m128i selected;
            if constexpr (op == VLT) selected = _mm_or_si128(_mm_cmplt_epi16(a, b), _mm_and_si128(equal, both));
            if constexpr (op == VEQ) selected = _mm_andnot_si128(unequal, equal);
            if constexpr (op == VNE) selected = _mm_or_si128(invert(equal), unequal);
            if constexpr (op == VGE) selected = _mm_or_si128(_mm_cmpgt_epi16(a, b), _mm_andnot_si128(both, equal));
            set(s.compare_, selected), set(s.clip_, zero());
            result = low = pick(selected, a, b);
        } else if constexpr (op == VCL) {
            const __m128i opposite = get(s.carry_), unequal = get(s.unequal_), extension = get(s.extension_);
            const __m128i sum = _mm_add_epi16(a, b);
            const __m128i overflow = below(sum, a), is_zero = _mm_cmpeq_epi16(sum, zero());
            const __m128i at_most = _mm_or_si128(invert(overflow), is_zero), none = _mm_andnot_si128(overflow, is_zero);
            const __m128i keep_low = _mm_or_si128(unequal, invert(opposite)), keep_high = _mm_or_si128(unequal, opposite);
            const __m128i select_low = pick(keep_low, get(s.compare_), pick(extension, at_most, none));
            const __m128i select_high = pick(keep_high, get(s.clip_), invert(below(a, b)));
            set(s.compare_, select_low), set(s.clip_, select_high);
            result = low = pick(opposite, pick(select_low, _mm_sub_epi16(zero(), b), a), pick(select_high, b, a));
        } else if constexpr (op == VCH || op == VCR) {
            const __m128i opposite = sign(_mm_xor_si128(a, b)), same = invert(opposite);
            // a + b for opposite signs and a - b for equal ones: neither overflows.
            const __m128i difference = _mm_add_epi16(a, _mm_sub_epi16(_mm_xor_si128(b, same), same));
            const __m128i negative = sign(difference), is_zero = _mm_cmpeq_epi16(difference, zero()), b_negative = sign(b);
            const __m128i reached = op == VCH ? _mm_or_si128(negative, is_zero) : negative;
            const __m128i select_low = pick(opposite, reached, b_negative);
            const __m128i select_high = pick(opposite, b_negative, invert(negative));
            set(s.compare_, select_low), set(s.clip_, select_high);
            __m128i flipped = invert(b);
            if constexpr (op == VCH) {
                flipped = _mm_sub_epi16(zero(), b);
                set(s.carry_, opposite);
                set(s.unequal_, invert(_mm_or_si128(is_zero, _mm_cmpeq_epi16(_mm_xor_si128(a, b), ones()))));
                set(s.extension_, _mm_and_si128(opposite, _mm_cmpeq_epi16(difference, ones())));
            }
            result = low = pick(opposite, pick(select_low, flipped, a), pick(select_high, b, a));
        } else if constexpr (op == VMRG) {
            result = low = pick(get(s.compare_), a, b);
        } else if constexpr (op == VAND) {
            result = low = _mm_and_si128(a, b);
        } else if constexpr (op == VNAND) {
            result = low = invert(_mm_and_si128(a, b));
        } else if constexpr (op == VOR) {
            result = low = _mm_or_si128(a, b);
        } else if constexpr (op == VNOR) {
            result = low = invert(_mm_or_si128(a, b));
        } else if constexpr (op == VXOR) {
            result = low = _mm_xor_si128(a, b);
        } else if constexpr (op == VNXOR) {
            result = low = invert(_mm_xor_si128(a, b));
        } else {  // the reserved ones
            result = zero(), low = _mm_add_epi16(a, b);
        }
        set(s.low_, low);
        if constexpr (op == VADD || op == VSUB || (op >= VLT && op <= VMRG && op != VCH)) set(s.carry_, zero()), set(s.unequal_, zero());
        if constexpr (op == VCL || op == VCR) set(s.extension_, zero());
        return result;
    }

    template <unsigned op>
    static void lanes(RspSimd& s, std::uint32_t word) noexcept {
        const unsigned element = (word >> 21) & 15, source = (word >> 11) & 31;
        const __m128i a = get(s.registers_[source]);
        const __m128i b = _mm_shuffle_epi8(get(s.registers_[(word >> 16) & 31]), _mm_load_si128(reinterpret_cast<const __m128i*>(&kSelect[element])));
        __m128i result;
        if constexpr (op <= VMADH) result = multiply<op>(s, source, a, b);
        else result = alu<op>(s, a, b);
        set(s.registers_[(word >> 6) & 31], result);
    }

    template <unsigned op>
    static constexpr AluOp select() {
        if constexpr (op == VNOP || op == VNULL) return &nothing;
        else if constexpr (op == VSAR) return &vsar;
        else if constexpr (op >= VRCP && op <= VRSQH) return &divide<op>;
        else return &lanes<op>;
    }
    template <std::size_t... op>
    static constexpr std::array<AluOp, 64> table(std::index_sequence<op...>) { return {select<static_cast<unsigned>(op)>()...}; }

    // ---- LWC2 and SWC2 ----

    static std::uint32_t address(std::uint32_t word, std::uint32_t base, unsigned scale) {
        const int offset = static_cast<int>(word & 63) - static_cast<int>(word & 64);
        return base + static_cast<std::uint32_t>(offset * static_cast<int>(scale));
    }
    static __m128i swap_bytes(__m128i x) { return _mm_or_si128(_mm_slli_epi16(x, 8), _mm_srli_epi16(x, 8)); }

    static void no_memory(RspSimd&, std::uint32_t, std::uint32_t, std::uint8_t*) noexcept {}

    // BV, SV, LV, DV and QV. Loads end with the vector, stores wrap around it.
    template <unsigned operation, bool store>
    static void simple(RspSimd& s, std::uint32_t word, std::uint32_t base, std::uint8_t* dmem) noexcept {
        const unsigned element = (word >> 7) & 15;
        auto& vector = s.registers_[(word >> 16) & 31];
        const std::uint32_t at = address(word, base, 1U << operation);
        if constexpr (operation == 4) {
            if (element == 0 && (at & 15) == 0) {
                auto* m = reinterpret_cast<__m128i*>(dmem + (at & 0xFF0));
                if constexpr (store) _mm_storeu_si128(m, swap_bytes(get(vector)));
                else set(vector, swap_bytes(_mm_loadu_si128(m)));
                return;
            }
        } else if constexpr (operation == 3) {
            if ((element & 1) == 0 && element <= 8 && (at & 0xFFF) <= 0xFF8) {
                auto* m = reinterpret_cast<__m128i*>(dmem + (at & 0xFFF));
                auto* v = reinterpret_cast<__m128i*>(reinterpret_cast<std::uint8_t*>(vector.data()) + element);
                if constexpr (store) _mm_storel_epi64(m, swap_bytes(_mm_loadl_epi64(v)));
                else _mm_storel_epi64(v, swap_bytes(_mm_loadl_epi64(m)));
                return;
            }
        } else if constexpr (operation == 1) {
            if ((element & 1) == 0 && (at & 0xFFF) <= 0xFFE) {
                std::uint8_t* m = dmem + (at & 0xFFF);
                std::uint16_t& lane = vector[element / 2];
                if constexpr (store) m[0] = static_cast<std::uint8_t>(lane >> 8), m[1] = static_cast<std::uint8_t>(lane);
                else lane = static_cast<std::uint16_t>((m[0] << 8) | m[1]);
                return;
            }
        }
        const unsigned width = operation == 4 ? 16 - (at & 15) : 1U << operation;
        transfer<store>(vector, element, store ? width : std::min(width, 16 - element), at, dmem);
    }

    template <bool store>
    static void transfer(Vector& vector, unsigned start, unsigned count, std::uint32_t at, std::uint8_t* dmem) {
        for (unsigned i = 0; i < count; ++i) {
            if constexpr (store) dmem[(at + i) & 0xFFF] = byte(vector, start + i);
            else set_byte(vector, start + i, dmem[(at + i) & 0xFFF]);
        }
    }

    // RV: the other side of the aligned quadword.
    template <bool store>
    static void rest(RspSimd& s, std::uint32_t word, std::uint32_t base, std::uint8_t* dmem) noexcept {
        const unsigned element = (word >> 7) & 15;
        auto& vector = s.registers_[(word >> 16) & 31];
        const std::uint32_t at = address(word, base, 16);
        const unsigned within = at & 15;
        if constexpr (store) {
            transfer<true>(vector, element + 16 - within, within, at & ~15U, dmem);
        } else if (within > element) {
            transfer<false>(vector, 16 - (within - element), within - element, at & ~15U, dmem);
        }
    }

    // The packed and transposed ones, as RspVector::access_memory has them.
    template <unsigned operation>
    static void load_packed(RspSimd& s, std::uint32_t word, std::uint32_t base, std::uint8_t* dmem) noexcept {
        const unsigned element = (word >> 7) & 15, reg = (word >> 16) & 31;
        auto& vector = s.registers_[reg];
        const std::uint32_t at = address(word, base, operation == 6 || operation == 7 ? 8 : 16);
        const std::uint32_t aligned = at & ~7U;
        const unsigned start = (at & 7) - element;
        const auto read = [dmem](std::uint32_t a) { return dmem[a & 0xFFF]; };
        if constexpr (operation == 6 || operation == 7 || operation == 8) {  // LPV, LUV, LHV
            constexpr unsigned stride = operation == 8 ? 2 : 1, shift = operation == 6 ? 8 : 7;
            for (unsigned i = 0; i < 8; ++i) {
                vector[i] = static_cast<std::uint16_t>(read(aligned + ((start + i * stride) & 15)) << shift);
            }
        } else if constexpr (operation == 9) {  // LFV
            Vector packed{};
            for (unsigned i = 0; i < 8; ++i) {
                const unsigned index = start + (i & 3) * 4 + (i & 4) * 2;
                packed[i] = static_cast<std::uint16_t>(read(aligned + (index & 15)) << 7);
            }
            for (unsigned i = element; i < std::min(element + 8, 16U); ++i) set_byte(vector, i, byte(packed, i));
        } else {  // LTV
            const unsigned first = element + (at & 8);
            for (unsigned i = 0; i < 8; ++i) {
                auto& row = s.registers_[(reg & ~7U) + (((element / 2) + i) & 7)];
                const unsigned pos = first + 2 * i;
                row[i] = static_cast<std::uint16_t>((read(aligned + (pos & 15)) << 8) | read(aligned + ((pos + 1) & 15)));
            }
        }
    }
    template <unsigned operation>
    static void store_packed(RspSimd& s, std::uint32_t word, std::uint32_t base, std::uint8_t* dmem) noexcept {
        const unsigned element = (word >> 7) & 15, reg = (word >> 16) & 31;
        const auto& vector = s.registers_[reg];
        const std::uint32_t at = address(word, base, operation == 6 || operation == 7 ? 8 : 16);
        const std::uint32_t aligned = at & ~7U;
        const unsigned within = at & 7;
        const auto write = [dmem](std::uint32_t a, unsigned value) { dmem[a & 0xFFF] = static_cast<std::uint8_t>(value); };
        if constexpr (operation == 6 || operation == 7) {  // SPV, SUV exchange which half uses each shift
            for (unsigned i = 0; i < 8; ++i) {
                const unsigned pos = (element + i) & 15;
                const bool high_byte = (pos < 8) == (operation == 6);
                write(at + i, vector[pos & 7] >> (high_byte ? 8 : 7));
            }
        } else if constexpr (operation == 8) {  // SHV
            for (unsigned i = 0; i < 8; ++i) {
                const unsigned pos = element + 2 * i;
                write(aligned + ((within + 2 * i) & 15), (unsigned{byte(vector, pos)} << 1) | (byte(vector, pos + 1) >> 7));
            }
        } else if constexpr (operation == 9) {  // SFV: a sparse map of lanes; the other elements write zeros
            constexpr std::array first_lane{0, 6, -1, -1, 1, 7, -1, -1, 4, -1, -1, 3, 5, -1, -1, 0};
            const int first = first_lane[element];
            for (unsigned i = 0; i < 4; ++i) {
                const auto lane = static_cast<unsigned>(first);
                write(aligned + ((within + 4 * i) & 15), first < 0 ? 0U : vector[(lane & 4) | ((lane + i) & 3)] >> 7);
            }
        } else if constexpr (operation == 10) {  // SWV
            for (unsigned i = 0; i < 16; ++i) write(aligned + ((within + i) & 15), byte(vector, element + i));
        } else {  // STV
            const unsigned first = element & ~1U;
            for (unsigned i = 0; i < 8; ++i) {
                const auto& row = s.registers_[(reg & ~7U) + i];
                const unsigned pos = 2 * i - first;
                write(aligned + ((within + pos) & 15), byte(row, pos));
                write(aligned + ((within + pos + 1) & 15), byte(row, pos + 1));
            }
        }
    }
};

const std::array<RspSimd::AluOp, 64> RspSimd::kAlu = RspSimd::Ops::table(std::make_index_sequence<64>{});

RspSimd::MemoryOp RspSimd::memory_op(std::uint32_t word) {
    using O = Ops;
    static constexpr std::array<MemoryOp, 32> kLoads{
        &O::simple<0, false>, &O::simple<1, false>, &O::simple<2, false>, &O::simple<3, false>, &O::simple<4, false>, &O::rest<false>,
        &O::load_packed<6>, &O::load_packed<7>, &O::load_packed<8>, &O::load_packed<9>, &O::no_memory, &O::load_packed<11>};
    static constexpr std::array<MemoryOp, 32> kStores{
        &O::simple<0, true>, &O::simple<1, true>, &O::simple<2, true>, &O::simple<3, true>, &O::simple<4, true>, &O::rest<true>,
        &O::store_packed<6>, &O::store_packed<7>, &O::store_packed<8>, &O::store_packed<9>, &O::store_packed<10>, &O::store_packed<11>};
    const MemoryOp op = ((word >> 26) == 0x3A ? kStores : kLoads)[(word >> 11) & 31];
    return op ? op : &O::no_memory;
}

std::uint32_t RspSimd::read_control(unsigned reg) const {
    if (reg & 2) return bits(extension_);
    const unsigned value = (reg & 3) == 0 ? bits(carry_) | bits(unequal_) << 8 : bits(compare_) | bits(clip_) << 8;
    return static_cast<std::uint32_t>(static_cast<std::int16_t>(value));
}

void RspSimd::write_control(unsigned reg, std::uint32_t value) {
    if (reg & 2) {
        set_bits(extension_, value & 0xFF);
    } else if ((reg & 3) == 0) {
        set_bits(carry_, value & 0xFF), set_bits(unequal_, (value >> 8) & 0xFF);
    } else {
        set_bits(compare_, value & 0xFF), set_bits(clip_, (value >> 8) & 0xFF);
    }
}

void RspSimd::execute(std::uint32_t word, std::uint32_t& scalar) {
    if (word & (1U << 25)) {
        kAlu[word & 63](*this, word);
        return;
    }
    const unsigned reg = (word >> 11) & 31, element = (word >> 7) & 15;
    auto& vector = registers_[reg];
    switch ((word >> 21) & 15) {
        case 0:  // MFC2 wraps the second byte at element 15.
            scalar = static_cast<std::uint32_t>(static_cast<std::int16_t>((byte(vector, element) << 8) | byte(vector, element + 1)));
            break;
        case 2: scalar = read_control(reg); break;  // CFC2
        case 4:                                     // MTC2 truncates at element 15.
            set_byte(vector, element, static_cast<std::uint8_t>(scalar >> 8));
            if (element != 15) set_byte(vector, element + 1, static_cast<std::uint8_t>(scalar));
            break;
        case 6: write_control(reg, scalar); break;  // CTC2
        default: break;
    }
}

void RspSimd::divide(unsigned op, Vector& dest, unsigned lane, std::uint16_t input) {
    if (op == VRCPH || op == VRSQH) {
        div_input_ = input;
        div_high_pending_ = true;
        dest[lane] = div_output_;
        return;
    }
    std::int32_t operand = static_cast<std::int16_t>(input);
    if (div_high_pending_ && (op == VRCPL || op == VRSQL)) {
        operand = static_cast<std::int32_t>((std::uint32_t{div_input_} << 16) | input);
    }
    const auto result = rsp_reciprocal(operand, op == VRSQ || op == VRSQL);
    div_high_pending_ = false;
    div_output_ = static_cast<std::uint16_t>(result >> 16);
    dest[lane] = static_cast<std::uint16_t>(result);
}

std::int64_t RspSimd::accumulator(unsigned lane) const {
    return std::int64_t{static_cast<std::int16_t>(high_[lane])} * (1LL << 32) + (std::int64_t{middle_[lane]} << 16) + low_[lane];
}

void RspSimd::set_accumulator(unsigned lane, std::int64_t value) {
    low_[lane] = static_cast<std::uint16_t>(value);
    middle_[lane] = static_cast<std::uint16_t>(value >> 16);
    high_[lane] = static_cast<std::uint16_t>(value >> 32);
}

RspSimd::Saved RspSimd::save() const {
    Saved saved;
    saved.registers = registers_;
    for (unsigned lane = 0; lane < 8; ++lane) saved.accumulator[lane] = accumulator(lane);
    saved.vco = static_cast<std::uint16_t>(bits(carry_) | bits(unequal_) << 8);
    saved.vcc = static_cast<std::uint16_t>(bits(compare_) | bits(clip_) << 8);
    saved.vce = static_cast<std::uint8_t>(bits(extension_));
    return saved;
}

void RspSimd::load(const Saved& saved) {
    registers_ = saved.registers;
    for (unsigned lane = 0; lane < 8; ++lane) set_accumulator(lane, saved.accumulator[lane]);
    write_control(0, saved.vco);
    write_control(1, saved.vcc);
    write_control(2, saved.vce);
}

}  // namespace ezy::n64
#endif
