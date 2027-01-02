#include <bit>
#include <cmath>
#include <cstring>

#include "gc/gekko/thp.hpp"

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif
#if defined(__GNUC__) || defined(__clang__)
#define EZY_FMA __attribute__((target("avx,fma")))
#else
#define EZY_FMA  // the whole file is compiled for it: processors are slow to go from AVX to SSE and back
#endif

// The transform of Nintendo's video library: see thp.hpp.
namespace ezy::gc::thp {

#if defined(_M_X64) || defined(__x86_64__)
namespace {

std::uint32_t big32(const std::uint8_t* p) { return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3]; }

EZY_FMA inline __m256 add(__m256 a, __m256 b) { return _mm256_add_ps(a, b); }
EZY_FMA inline __m256 sub(__m256 a, __m256 b) { return _mm256_sub_ps(a, b); }
EZY_FMA inline __m256 mul(__m256 a, __m256 b) { return _mm256_mul_ps(a, b); }
// a * c + b, a * c - b and -(a * c - b), rounded once; the last changes sign after that.
EZY_FMA inline __m256 madd(__m256 a, __m256 c, __m256 b) { return _mm256_fmadd_ps(a, c, b); }
EZY_FMA inline __m256 msub(__m256 a, __m256 c, __m256 b) { return _mm256_fmsub_ps(a, c, b); }
EZY_FMA inline __m256 nmsub(__m256 a, __m256 c, __m256 b) { return _mm256_xor_ps(_mm256_fmsub_ps(a, c, b), _mm256_set1_ps(-0.0f)); }
EZY_FMA inline __m256 choose(__m256 when, __m256 a, __m256 b) { return _mm256_blendv_ps(b, a, when); }

// Big-endian in memory.
EZY_FMA inline __m128 swap_bytes(__m128 v) {
    return _mm_castsi128_ps(_mm_shuffle_epi8(_mm_castps_si128(v), _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
}
EZY_FMA inline __m256 swap_bytes(__m256 v) {
    return _mm256_insertf128_ps(_mm256_castps128_ps256(swap_bytes(_mm256_castps256_ps128(v))), swap_bytes(_mm256_extractf128_ps(v, 1)), 1);
}

// Rows for columns.
EZY_FMA inline void turn(__m256* v) {
    const auto a0 = _mm256_unpacklo_ps(v[0], v[1]), a1 = _mm256_unpackhi_ps(v[0], v[1]), a2 = _mm256_unpacklo_ps(v[2], v[3]), a3 = _mm256_unpackhi_ps(v[2], v[3]),
               a4 = _mm256_unpacklo_ps(v[4], v[5]), a5 = _mm256_unpackhi_ps(v[4], v[5]), a6 = _mm256_unpacklo_ps(v[6], v[7]), a7 = _mm256_unpackhi_ps(v[6], v[7]);
    const auto b0 = _mm256_shuffle_ps(a0, a2, 0x44), b1 = _mm256_shuffle_ps(a0, a2, 0xEE), b2 = _mm256_shuffle_ps(a1, a3, 0x44), b3 = _mm256_shuffle_ps(a1, a3, 0xEE),
               b4 = _mm256_shuffle_ps(a4, a6, 0x44), b5 = _mm256_shuffle_ps(a4, a6, 0xEE), b6 = _mm256_shuffle_ps(a5, a7, 0x44), b7 = _mm256_shuffle_ps(a5, a7, 0xEE);
    v[0] = _mm256_permute2f128_ps(b0, b4, 0x20), v[1] = _mm256_permute2f128_ps(b1, b5, 0x20), v[2] = _mm256_permute2f128_ps(b2, b6, 0x20), v[3] = _mm256_permute2f128_ps(b3, b7, 0x20);
    v[4] = _mm256_permute2f128_ps(b0, b4, 0x31), v[5] = _mm256_permute2f128_ps(b1, b5, 0x31), v[6] = _mm256_permute2f128_ps(b2, b6, 0x31), v[7] = _mm256_permute2f128_ps(b3, b7, 0x31);
}
// The coefficients of each column, as floats.
EZY_FMA inline void load_columns(const std::uint8_t* in, __m256* v) {
    const auto order = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    __m128i r[8];
    for (int i = 0; i < 8; ++i) r[i] = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in + 16 * i)), order);
    const auto a0 = _mm_unpacklo_epi16(r[0], r[1]), a1 = _mm_unpackhi_epi16(r[0], r[1]), a2 = _mm_unpacklo_epi16(r[2], r[3]), a3 = _mm_unpackhi_epi16(r[2], r[3]),
               a4 = _mm_unpacklo_epi16(r[4], r[5]), a5 = _mm_unpackhi_epi16(r[4], r[5]), a6 = _mm_unpacklo_epi16(r[6], r[7]), a7 = _mm_unpackhi_epi16(r[6], r[7]);
    const __m128i b[8]{_mm_unpacklo_epi32(a0, a2), _mm_unpackhi_epi32(a0, a2), _mm_unpacklo_epi32(a1, a3), _mm_unpackhi_epi32(a1, a3),
                       _mm_unpacklo_epi32(a4, a6), _mm_unpackhi_epi32(a4, a6), _mm_unpacklo_epi32(a5, a7), _mm_unpackhi_epi32(a5, a7)};
    for (int i = 0; i < 4; ++i) {  // each of b has the top or the bottom half of two columns
        const auto upper = b[i], lower = b[i + 4];
        const auto low = _mm256_insertf128_si256(_mm256_castsi128_si256(_mm_cvtepi16_epi32(upper)), _mm_cvtepi16_epi32(lower), 1);
        const auto high = _mm256_insertf128_si256(_mm256_castsi128_si256(_mm_srai_epi32(_mm_unpackhi_epi16(upper, upper), 16)), _mm_srai_epi32(_mm_unpackhi_epi16(lower, lower), 16), 1);
        v[2 * i] = _mm256_cvtepi32_ps(low), v[2 * i + 1] = _mm256_cvtepi32_ps(high);
    }
}
EZY_FMA inline void store_pixels(std::uint8_t* to, __m256 v, __m256 scale) {
    v = _mm256_min_ps(_mm256_max_ps(mul(v, scale), _mm256_setzero_ps()), _mm256_set1_ps(255.0f));
    const auto whole = _mm256_cvttps_epi32(v);
    const auto words = _mm_packs_epi32(_mm256_castsi256_si128(whole), _mm256_extractf128_si256(whole, 1));
    _mm_storel_epi64(reinterpret_cast<__m128i*>(to), _mm_packus_epi16(words, words));
}

// With coefficients that are integers, these factors, scales and constants, what the transform adds is
// always a multiple of 2^-30 at first, and of 2^-23 times less after each of its four products in a
// row. So every result is zero or at least 2^-122: nothing here can leave the range of a single.
constexpr float kLeastFactor = 0x1p-7f, kMostFactor = 0x1p20f;
bool within(float v, float least, float most) { return std::fabs(v) >= least && std::fabs(v) <= most; }

}  // namespace

EZY_FMA bool Factors::load(const std::uint8_t* from) {
    auto same = _mm_set1_epi32(-1);
    for (std::size_t i = 0; i < kBytes; i += 16)
        same = _mm_and_si128(same, _mm_cmpeq_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(from + i)), _mm_load_si128(reinterpret_cast<const __m128i*>(&raw[i]))));
    if (_mm_movemask_epi8(same) == 0xFFFF) return good;
    std::memcpy(raw.data(), from, kBytes);
    good = true;
    for (std::size_t i = 0; i < 64; ++i) {
        const auto v = std::bit_cast<float>(big32(from + 4 * i));
        good = good && v > 0 && within(v, kLeastFactor, kMostFactor);
        columns[i % 8 * 8 + i / 8] = v;
    }
    return good;
}

// The names are the registers'. Eight rows at once, and then eight columns.
EZY_FMA unsigned transform(Which which, const std::uint8_t* in, const Factors& factors, std::uint8_t* middle, std::uint8_t* top,
                           std::uint8_t* bottom, const Constants& constants, float in_scale, float out_scale) {
    for (const float c : constants)
        if (!within(c, 1.0f, 0x1p12f)) return 0;
    if (!factors.good || !within(in_scale, 1.0f, 0x1p8f) || !within(out_scale, 0x1p-20f, 0x1p20f)) return 0;
    const auto f25 = _mm256_set1_ps(constants[0]), f26 = _mm256_set1_ps(constants[1]), f27 = _mm256_set1_ps(constants[2]),
               f28 = _mm256_set1_ps(constants[3]), f29 = _mm256_set1_ps(constants[4]);
    const auto zero = _mm256_setzero_ps();
    __m256 v[8], q[8];
    load_columns(in, v);
    // A row goes one of four ways: with any of its last four coefficients, of the two before, or of the
    // second, or with none. All give the same but for the rounding of some numbers.
    const auto any = _mm256_cmp_ps(_mm256_or_ps(_mm256_or_ps(v[4], v[5]), _mm256_or_ps(v[6], v[7])), zero, _CMP_NEQ_UQ);
    const auto more = _mm256_or_ps(any, _mm256_cmp_ps(_mm256_or_ps(v[2], v[3]), zero, _CMP_NEQ_UQ));
    const auto second = _mm256_or_ps(more, _mm256_cmp_ps(v[1], zero, _CMP_NEQ_UQ));
    for (int i = 0; i < 8; ++i) q[i] = _mm256_load_ps(&factors.columns[static_cast<std::size_t>(8 * i)]), v[i] = mul(v[i], _mm256_set1_ps(in_scale));
    const auto c0 = mul(v[0], q[0]), c1 = mul(v[1], q[1]), c2 = mul(v[2], q[2]), c3 = mul(v[3], q[3]);
    {
        const auto a0 = madd(v[4], q[4], c0), b0 = nmsub(v[4], q[4], c0), d0 = nmsub(v[6], q[6], c2), e0 = madd(v[6], q[6], c2);
        const auto f2 = msub(d0, f29, e0), sum = add(c0, c2), difference = sub(c0, c2);
        const auto r0 = choose(any, add(a0, e0), sum), r3 = choose(any, sub(a0, e0), difference);
        const auto r1 = choose(any, add(b0, f2), choose(more, madd(c2, f29, difference), c0));
        const auto r2 = choose(any, sub(b0, f2), choose(more, nmsub(c2, f29, sum), c0));

        const auto a1 = choose(any, madd(v[5], q[5], c3), c3), b1 = choose(any, nmsub(v[5], q[5], c3), c3);
        const auto e1 = choose(any, madd(v[7], q[7], c1), c1), d1 = choose(any, nmsub(v[7], q[7], c1), c1);
        const auto f8 = mul(sub(d1, b1), f28), s0 = add(a1, e1);
        const auto f6 = sub(nmsub(b1, f26, f8), s0), f5 = madd(sub(a1, e1), f29, f6), f4 = sub(msub(d1, f27, f8), f5);
        // With the second one alone the library takes other products.
        const auto g1 = msub(c1, f28, c1), g2 = msub(c1, f29, g1), g3 = nmsub(c1, sub(f28, f27), g2);
        const auto minus = _mm256_set1_ps(-0.0f);
        const auto s1 = choose(more, f6, g1), s2 = choose(more, _mm256_xor_ps(f5, minus), g2), s3 = choose(more, _mm256_xor_ps(f4, minus), g3);
        v[0] = add(r0, s0), v[1] = add(r1, s1), v[2] = add(r2, s2), v[3] = add(r3, s3);
        v[4] = sub(r3, s3), v[5] = sub(r2, s2), v[6] = sub(r1, s1), v[7] = sub(r0, s0);
    }
    turn(v);
    for (int i = 0; i < 8; ++i) _mm256_storeu_ps(reinterpret_cast<float*>(middle + 32 * i), swap_bytes(v[i]));
    {
        const auto unit = _mm256_set1_ps(out_scale);
        const auto e0 = add(add(v[0], v[4]), f25), e1 = add(sub(v[0], v[4]), f25), e2 = add(v[2], v[6]), e3 = msub(sub(v[2], v[6]), f29, e2);
        const auto f0 = add(e0, e2), f3 = sub(e0, e2), f1 = add(e1, e3), f2 = sub(e1, e3);
        const auto o0 = add(v[5], v[3]), o1 = add(v[1], v[7]), o2 = sub(v[5], v[3]), o3 = sub(v[1], v[7]);
        const auto f7 = add(o1, o0), f8 = mul(add(o2, o3), f28);
        const auto f6 = sub(madd(o2, f26, f8), f7), f5 = msub(sub(o1, o0), f29, f6), f4 = add(msub(o3, f27, f8), f5);
        store_pixels(top, add(f0, f7), unit);
        store_pixels(top + 8, add(f1, f6), unit);
        store_pixels(top + 16, add(f2, f5), unit);
        store_pixels(top + 24, sub(f3, f4), unit);
        store_pixels(bottom, add(f3, f4), unit);
        store_pixels(bottom + 8, sub(f2, f5), unit);
        store_pixels(bottom + 16, sub(f1, f6), unit);
        store_pixels(bottom + 24, sub(f0, f7), unit);
    }
    // The instructions: of the rows, by the way of each one, of the columns, and of what is around.
    const auto last = [](int ways) { return static_cast<unsigned>(ways) >> 7; };
    const auto ways = [](int mask) { return static_cast<unsigned>(std::popcount(static_cast<unsigned>(mask))); };
    const int with_any = _mm256_movemask_ps(any), with_more = _mm256_movemask_ps(more), with_second = _mm256_movemask_ps(second);
    const auto rows = 8 + 22 * 8 + 15 * ways(with_second) + 5 * ways(with_more) + 8 * ways(with_any) +
                      (last(with_any) ? 0u : last(with_second) ? 1u : 0u) - (last(with_second) ? 0u : 7u);
    return rows + 54 * 3 + 37 + (which == Which::Transform ? 64 : 66);
}
#else
bool Factors::load(const std::uint8_t*) { return false; }
unsigned transform(Which, const std::uint8_t*, const Factors&, std::uint8_t*, std::uint8_t*, std::uint8_t*, const Constants&, float, float) { return 0; }
#endif

}  // namespace ezy::gc::thp
