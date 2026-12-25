// The per-pixel work that repeats most, texture filtering and the color combiner, prepared once
// per primitive and done on four channels at a time with SSE4.1. RdpRasterizer::sample_texel and
// combine() stay as the reference (tests/n64/test_rdp_pixel.cpp compares both) and are what other
// hosts run.
#include "n64/rdp_rasterizer.hpp"

#include <algorithm>
#include <tuple>

#include "n64/rdp_counters.hpp"

#if defined(_M_X64) || defined(__x86_64__)
#define EZY_N64_RDP_SIMD 1
#include <smmintrin.h>
#else
#define EZY_N64_RDP_SIMD 0
#endif

namespace ezy::n64 {

namespace {

// CombinerSetup::table's rows. The first eight are the combiner's own numbers.
enum Slot : std::uint8_t {
    kCombined, kTexel0, kTexel1, kPrimitive, kShade, kEnvironment, kOne, kZero,
    kNoise, kKeyCenter, kK4, kKeyScale, kLodFraction, kPrimLodFraction, kK5, kNextTexel0,
    // The alpha of the first six, in every channel.
    kCombinedAlpha, kTexel0Alpha, kTexel1Alpha, kPrimitiveAlpha, kShadeAlpha, kEnvironmentAlpha, kNextTexel0Alpha,
};

struct Fields { unsigned a, b, c, d, alpha_a, alpha_b, alpha_c, alpha_d; };
constexpr Fields kFirst{52, 28, 47, 15, 44, 12, 41, 9}, kLast{37, 24, 32, 6, 21, 3, 18, 0};

}  // namespace

RdpRasterizer::CombinerSetup RdpRasterizer::combiner_setup() const {
    static_assert(kNextTexel0Alpha + 1 == std::tuple_size_v<decltype(CombinerSetup::table)>);
    CombinerSetup setup;
    setup.two_cycles = cycle_type_ == 1;
    setup.simd = EZY_N64_RDP_SIMD != 0 && !(solid_.modes & (1ULL << 40));  // the chroma key is left to the reference
    const auto field = [this](unsigned shift, unsigned mask) {
        return static_cast<unsigned>(solid_.combine >> shift) & mask;
    };
    // In two-cycle mode the last cycle sees TEXEL1 as TEXEL0 and the next pixel's TEXEL0 as
    // TEXEL1. The first one sees no COMBINED.
    const auto resolve = [&](const Fields& f, bool has_combined, bool swapped) {
        const auto source = [&](unsigned slot) -> std::uint8_t {
            if (slot == kCombined && !has_combined) return kZero;
            if (swapped && slot == kTexel0) return kTexel1;
            if (swapped && slot == kTexel1) return kNextTexel0;
            return static_cast<std::uint8_t>(slot);
        };
        const auto alpha_of = [&](unsigned slot) -> std::uint8_t {
            const std::uint8_t from = source(slot);
            if (from == kZero) return kZero;
            return from == kNextTexel0 ? std::uint8_t{kNextTexel0Alpha} : static_cast<std::uint8_t>(kCombinedAlpha + from);
        };
        CombinerSetup::Cycle cycle;
        const unsigned a = field(f.a, 15), b = field(f.b, 15), c = field(f.c, 31);
        cycle.rgb[0] = a < 7 ? source(a) : a == 7 ? kNoise : kZero;
        cycle.rgb[1] = b < 6 ? source(b) : b == 6 ? kKeyCenter : b == 7 ? kK4 : kZero;
        cycle.rgb[2] = c < 6     ? source(c)
                       : c == 6  ? kKeyScale
                       : c < 13  ? alpha_of(c - 7)
                       : c == 13 ? kLodFraction
                       : c == 14 ? kPrimLodFraction
                       : c == 15 ? kK5
                                 : kZero;
        cycle.rgb[3] = source(field(f.d, 7));
        const unsigned alpha_c = field(f.alpha_c, 7);
        cycle.alpha[0] = source(field(f.alpha_a, 7));
        cycle.alpha[1] = source(field(f.alpha_b, 7));
        cycle.alpha[2] = alpha_c == 0 ? kLodFraction : alpha_c == 6 ? kPrimLodFraction : source(alpha_c);
        cycle.alpha[3] = source(field(f.alpha_d, 7));
        return cycle;
    };
    if (setup.two_cycles) setup.first = resolve(kFirst, false, false);
    setup.last = resolve(kLast, setup.two_cycles, setup.two_cycles);
    const auto uses = [&setup](std::uint8_t slot) {
        const auto in = [slot](const CombinerSetup::Cycle& cycle) {
            return std::count(cycle.rgb.begin(), cycle.rgb.end(), slot) + std::count(cycle.alpha.begin(), cycle.alpha.end(), slot) != 0;
        };
        return in(setup.last) || (setup.two_cycles && in(setup.first));
    };
    setup.next_texel0 = uses(kNextTexel0) || uses(kNextTexel0Alpha);

    const auto fill = [&setup](Slot slot, int r, int g, int b, int a) { setup.table[slot] = {r, g, b, a}; };
    const auto all = [&](Slot slot, unsigned value) {
        const int v = static_cast<int>(value);
        fill(slot, v, v, v, v);
    };
    const auto color = [&](Slot slot, Slot alpha, std::uint32_t rgba) {
        fill(slot, static_cast<int>(rgba >> 24), static_cast<int>((rgba >> 16) & 255), static_cast<int>((rgba >> 8) & 255),
             static_cast<int>(rgba & 255));
        all(alpha, rgba & 255);
    };
    setup.table = {};
    color(kPrimitive, kPrimitiveAlpha, solid_.primitive);
    color(kEnvironment, kEnvironmentAlpha, solid_.environment);
    all(kOne, 255);
    fill(kKeyCenter, static_cast<int>((key_r_ >> 8) & 255), static_cast<int>((key_gb_ >> 24) & 255),
         static_cast<int>((key_gb_ >> 8) & 255), 0);
    fill(kKeyScale, static_cast<int>(key_r_ & 255), static_cast<int>((key_gb_ >> 16) & 255), static_cast<int>(key_gb_ & 255), 0);
    all(kK4, static_cast<unsigned>(convert_ >> 9) & 0x1FF);
    all(kK5, static_cast<unsigned>(convert_) & 0x1FF);
    all(kPrimLodFraction, prim_lod_ & 0xFF);
    return setup;
}

RdpRasterizer::Rgba RdpRasterizer::combine(CombinerSetup& setup, const Rgba& texel0, const Rgba& texel1, const Rgba& shade,
                                           int lod_fraction, const Rgba& next_texel0) const {
#if EZY_N64_RDP_SIMD
    if (setup.simd) {
        const auto row = [&setup](unsigned slot) { return reinterpret_cast<__m128i*>(setup.table[slot].data()); };
        const auto input = [&](Slot slot, Slot alpha, const Rgba& value) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(value.data()));
            _mm_store_si128(row(slot), v);
            _mm_store_si128(row(alpha), _mm_shuffle_epi32(v, 0xFF));
        };
        input(kTexel0, kTexel0Alpha, texel0);
        input(kTexel1, kTexel1Alpha, texel1);
        input(kShade, kShadeAlpha, shade);
        if (setup.next_texel0) input(kNextTexel0, kNextTexel0Alpha, next_texel0);
        _mm_store_si128(row(kLodFraction), _mm_set1_epi32(lod_fraction));
        const unsigned noise = ((next_noise() & 7) << 6) | 0x20;  // 9 bits, signed
        _mm_store_si128(row(kNoise), _mm_set1_epi32(noise & 0x100 ? static_cast<int>(noise) - 0x200 : static_cast<int>(noise)));

        // (A - B) * C + D in each channel. Every input fits in 16 bits, so one multiply-add of
        // the pairs (A - B, D) and (C, 256) does it.
        const auto cycle = [&](const CombinerSetup::Cycle& c) {
            const auto term = [&](unsigned i) {
                return _mm_blend_epi16(_mm_load_si128(row(c.rgb[i])), _mm_load_si128(row(c.alpha[i])), 0xC0);
            };
            const __m128i ab = _mm_sub_epi16(term(0), term(1));
            const __m128i left = _mm_blend_epi16(ab, _mm_slli_epi32(term(3), 16), 0xAA);
            const __m128i right = _mm_blend_epi16(term(2), _mm_set1_epi32(256 << 16), 0xAA);
            const __m128i raw = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(left, right), _mm_set1_epi32(0x80)), 8);
            // Nine bits: 0 to 255 as they are, 256 to 383 are 255 and from 384 on, 0.
            const __m128i bias = _mm_set1_epi32(128);
            const __m128i value = _mm_sub_epi32(_mm_and_si128(_mm_add_epi32(raw, bias), _mm_set1_epi32(0x1FF)), bias);
            return _mm_min_epi16(_mm_max_epi32(value, _mm_setzero_si128()), _mm_set1_epi32(255));
        };
        if (setup.two_cycles) {
            const __m128i first = cycle(setup.first);
            _mm_store_si128(row(kCombined), first);
            _mm_store_si128(row(kCombinedAlpha), _mm_shuffle_epi32(first, 0xFF));
        }
        Rgba out;
        _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data()), cycle(setup.last));
        return out;
    }
#endif
    return combine(texel0, texel1, shade, lod_fraction, &next_texel0);
}

RdpRasterizer::Sampler RdpRasterizer::sampler(const Tile& tile) const {
    Sampler out;
    out.tile = &tile;
    const auto axis = [](unsigned descriptor, unsigned low, unsigned high) {
        Sampler::Axis a;
        a.shift = descriptor & 15;
        const unsigned mask = (descriptor >> 4) & 15;
        a.clamp = (descriptor & 0x200) != 0 || mask == 0;
        a.origin = static_cast<int>(low * 8);
        a.high = static_cast<int>(high);
        a.last = static_cast<int>(((high >> 2) - (low >> 2)) & 0x3FF) * 32;
        const unsigned period = mask == 0 ? 0 : 1U << std::min(mask, 10U);
        a.mirror = (descriptor & 0x100) ? period : 0;
        a.mask = period - 1;  // no mask: every bit
        return a;
    };
    const std::uint64_t descriptor = tile.descriptor, bounds = tile.bounds;
    const auto bound = [bounds](unsigned shift) { return static_cast<unsigned>(bounds >> shift) & 0xFFF; };
    out.s = axis(static_cast<unsigned>(descriptor), bound(44), bound(12));
    out.t = axis(static_cast<unsigned>(descriptor >> 10), bound(32), bound(0));
    const unsigned format = static_cast<unsigned>(descriptor >> 53) & 7;
    out.size = static_cast<unsigned>(descriptor >> 51) & 3;
    out.row = (static_cast<unsigned>(descriptor >> 41) & 0x1FF) * 16;
    out.base = (static_cast<unsigned>(descriptor >> 32) & 0x1FF) * 16;
    out.palette = (static_cast<unsigned>(descriptor >> 20) & 15) << 4;
    out.indexed = (solid_.modes & (1ULL << 47)) != 0;
    out.filter = (solid_.modes & (1ULL << 45)) != 0;
    out.average = (solid_.modes & (1ULL << 44)) != 0;
    using Kind = Sampler::Kind;
    if (out.indexed) out.kind = (solid_.modes >> 46) & 1 ? Kind::Ia16 : Kind::Rgba16;
    else if (out.size == 3) out.kind = Kind::Rgba32;
    else if (out.size <= 1 && format != 3) out.kind = Kind::I;
    else if (format != 0) out.kind = out.size == 2 ? Kind::Ia16 : out.size == 1 ? Kind::Ia8 : Kind::Ia4;
    else out.kind = Kind::Rgba16;
    return out;
}

RdpRasterizer::Rgba RdpRasterizer::sample(const Sampler& sampler, int s, int t) const {
#if EZY_N64_RDP_SIMD
    EZY_RDP_COUNT(texture_filter, (solid_.modes >> 45) & 1);
    EZY_RDP_COUNT(texture_palette, (solid_.modes >> 46) & 1);
    EZY_RDP_COUNT(texture_format, (sampler.tile->descriptor >> 53) & 7);
    EZY_RDP_COUNT(texture_size, (sampler.tile->descriptor >> 51) & 3);
    const auto place = [](const Sampler::Axis& axis, int coord) {
        coord = std::clamp(coord, -32768, 32767);
        coord = axis.shift < 11 ? coord >> axis.shift
                                : static_cast<std::int16_t>(static_cast<unsigned>(coord) << (16 - axis.shift));
        const int relative = coord - axis.origin;
        if (!axis.clamp) return relative;
        return (coord >> 3) >= axis.high ? axis.last : std::max(relative, 0);
    };
    const auto wrap = [](const Sampler::Axis& axis, int coord) {
        const auto bits = static_cast<unsigned>(coord);
        return (bits & axis.mirror ? ~bits : bits) & axis.mask;
    };
    s = place(sampler.s, s);
    t = place(sampler.t, t);
    // One texel as R, G, B and A bytes, R the lowest.
    const auto fetch = [&](unsigned x, unsigned y, unsigned bank) -> std::uint32_t {
        const auto& tmem = texture_.tmem;
        const unsigned row = sampler.base + y * sampler.row;
        if (sampler.kind == Sampler::Kind::Rgba32) {
            const unsigned index = ((row / 4 + x) ^ ((y & 1) * 2)) & 0x3FF;
            const std::uint32_t rg = tmem[index], ba = tmem[index | 0x400];
            return (rg >> 8) | ((rg & 255) << 8) | ((ba >> 8) << 16) | ((ba & 255) << 24);
        }
        const unsigned nibble = (row + (x << sampler.size)) ^ ((y & 1) * 8);
        std::uint32_t texel = tmem[(nibble >> 2) & (sampler.indexed ? 0x3FF : 0x7FF)];
        if (sampler.size == 0) texel = (texel >> (4 * (3 - (nibble & 3)))) & 15;
        else if (sampler.size == 1) texel = (texel >> (4 * (2 - (nibble & 3)))) & 255;
        if (sampler.indexed) {
            const unsigned entry = sampler.size == 0 ? sampler.palette | texel : sampler.size == 1 ? texel : texel >> 8;
            texel = tmem[0x400 + entry * 4 + bank];
        }
        switch (sampler.kind) {
            case Sampler::Kind::I: return (sampler.size == 0 ? texel * 17 : texel) * 0x01010101U;
            case Sampler::Kind::Ia16: return (texel >> 8) * 0x010101U | (texel & 255) << 24;
            case Sampler::Kind::Ia8: return (texel >> 4) * 17 * 0x010101U | (texel & 15) * 17 << 24;
            case Sampler::Kind::Ia4: return (((texel >> 1) * 0x49) >> 1) * 0x010101U | ((texel & 1) ? 0xFF000000U : 0);
            default: {
                const std::uint32_t rgb = (texel >> 11) | ((texel >> 6) & 31) << 8 | ((texel >> 1) & 31) << 16;
                return (rgb << 3) | ((rgb >> 2) & 0x070707) | ((texel & 1) ? 0xFF000000U : 0);
            }
        }
    };
    const auto lanes = [](std::uint32_t texel) { return _mm_cvtepu8_epi32(_mm_cvtsi32_si128(static_cast<int>(texel))); };
    Rgba out;
    const auto store = [&out](__m128i value) { _mm_storeu_si128(reinterpret_cast<__m128i*>(out.data()), value); };
    const unsigned s0 = wrap(sampler.s, s >> 5);
    const int wrapped_t = static_cast<int>(wrap(sampler.t, t >> 5));
    const unsigned t0 = static_cast<unsigned>(wrapped_t) & 255;
    if (!sampler.filter) {
        store(lanes(fetch(s0, t0, 0)));
        return out;
    }
    const unsigned s1 = wrap(sampler.s, (s >> 5) + 1);
    // The next row uses the wrapped offset from the first row's 8-bit address.
    const unsigned t1 = t0 + static_cast<unsigned>(std::max(static_cast<int>(wrap(sampler.t, (t >> 5) + 1)) - wrapped_t, -255));
    const int frac_s = s & 31, frac_t = t & 31;
    const bool upper = frac_s + frac_t >= 32;
    const unsigned bank = upper ? 3 : 0;
    const __m128i right = lanes(fetch(s1, t0, 1 ^ bank)), down = lanes(fetch(s0, t1, 2 ^ bank));
    if (sampler.average && frac_s == 16 && frac_t == 16) {
        const __m128i sum = _mm_add_epi32(_mm_add_epi32(right, down), _mm_add_epi32(lanes(fetch(s0, t0, 3)), lanes(fetch(s1, t1, 0))));
        store(_mm_srli_epi32(_mm_add_epi32(sum, _mm_set1_epi32(2)), 2));
        return out;
    }
    // The triangle on either side of the diagonal from top-right to bottom-left.
    const __m128i base = lanes(upper ? fetch(s1, t1, 0) : fetch(s0, t0, 0));
    const int weight_right = upper ? 32 - frac_t : frac_s, weight_down = upper ? 32 - frac_s : frac_t;
    const __m128i sum = _mm_add_epi32(_mm_mullo_epi16(base, _mm_set1_epi32(32 - weight_right - weight_down)),
                                      _mm_add_epi32(_mm_mullo_epi16(right, _mm_set1_epi32(weight_right)),
                                                    _mm_mullo_epi16(down, _mm_set1_epi32(weight_down))));
    store(_mm_srli_epi32(_mm_add_epi32(sum, _mm_set1_epi32(16)), 5));
    return out;
#else
    return sample_texel(*sampler.tile, s, t);
#endif
}

}  // namespace ezy::n64
