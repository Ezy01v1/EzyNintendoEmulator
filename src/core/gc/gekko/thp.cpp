#include "gc/gekko/thp.hpp"

#include <bit>
#include <cmath>
#include <cstring>

#include "gc/gekko/known_code.hpp"

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define EZY_THP 1
#endif
#if defined(__GNUC__) || defined(__clang__)
#define EZY_FMA __attribute__((target("fma,ssse3")))
#else
#define EZY_FMA
#endif

namespace ezy::gc::thp {

Loop loop_at(std::span<const std::uint8_t> ram, std::size_t at) {
    // psq_l f10,0(r3),0,qr5; ps_msub f9,f9,f29,f7 and cmpwi r6,28
    constexpr std::uint32_t kRows = 0xE1435000, kColumns = 0x11293F78, kCodes = 0x2C06001C;
    // Two functions have them, with a couple of instructions the other way round.
    constexpr std::uint64_t kRowCode[]{0x4669D4BA52C257F8, 0x60C2008AE33B1C15}, kCodeCode = 0x32D36E90C1DBB015, kColumnCode[]{0x14167400D8809788, 0x40F3FD10FF4C357C};
    if (at + 4 > ram.size()) return Loop::None;
    const auto* code = ram.data() + at;
    const auto first = std::uint32_t{code[0]} << 24 | std::uint32_t{code[1]} << 16 | std::uint32_t{code[2]} << 8 | code[3];
    const auto loop = first == kRows ? Loop::Rows : first == kColumns ? Loop::Columns : first == kCodes ? Loop::Codes : Loop::None;
    if (loop == Loop::None || at + loop_bytes(loop) > ram.size()) return Loop::None;
    const auto hash = code_hash(code, loop_bytes(loop) / 4);
    if (loop == Loop::Codes) return hash == kCodeCode ? loop : Loop::None;
    const auto& known = loop == Loop::Rows ? kRowCode : kColumnCode;
    return hash == known[0] || hash == known[1] ? loop : Loop::None;
}

bool read_codes(Codes& codes, const CodeTables& tables, std::uint8_t* out, FindPage find, void* owner, unsigned most, unsigned& count) {
    const auto* const table = tables.table;
    const auto big = [](const std::uint8_t* p) { return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3]; };
    // The largest code of each length, and where the values of that length start less its first code.
    const auto last = [&](std::uint32_t length) { return static_cast<std::int32_t>(big(table + 68 + 4 * length)); };
    constexpr std::uint32_t kLongest = 16, kNone = ~0u, kLong = 255;
    std::uint32_t page = kNone;
    const std::uint8_t* bytes = nullptr;
    count = 0;
    auto now = codes;
    // Gives up if what follows cannot be read here: the game's own code goes on from `codes`.
    const auto next_word = [&] {
        now.at += 4;
        if (now.at >> 12 != page) {
            bytes = (now.at & 3) ? nullptr : find(owner, now.at & ~4095u);
            page = bytes ? now.at >> 12 : kNone;
        }
        if (!bytes) return false;
        now.word = big(bytes + (now.at & 4095));
        return true;
    };
    while (count < most) {
        auto& [word, bit, at, place] = now;
        unsigned steps = 0;
        std::uint32_t value = 0, length = 0, code = 0;
        if (bit == 0 || bit > 33 || place > 63) return false;
        const auto value_of = [&] {
            const auto i = code + big(table + 140 + 4 * length);
            if (i > 255) return false;
            value = tables.values[i];
            return true;
        };
        if (bit <= 32) code = std::rotl(word, static_cast<int>(bit + 4)) & 31;
        if (bit <= 28) {
            value = table[code];
            if (value != kLong) {
                bit += table[32 + code];
                steps = 10;
            } else {  // longer than these 5 bits
                bit += 5;
                length = 5;
                steps = 14;
                bool fresh = false;  // the code goes on in the next word
                for (;;) {
                    if (bit == 33) {
                        if (!next_word()) return false;
                        code = code << 1 | word >> 31;
                        bit = 2;
                        fresh = true;
                        steps += 11;
                    } else {
                        code = code << 1 | (std::rotl(word, static_cast<int>(bit)) & 1);
                        ++bit;
                        steps += 8;
                    }
                    if (++length > kLongest) return false;
                    if (static_cast<std::int32_t>(code) <= last(length)) break;
                    if (!fresh) steps += 3;
                }
                if (!value_of()) return false;
                steps += fresh ? 8 : 7;
            }
        } else if (bit == 33) {
            if (!next_word()) return false;
            code = word >> 27;
            value = table[code];
            bit = table[32 + code] + 1u;
            steps = 16;
            if (value == kLong) {
                steps += 1;
                length = 5;
                do {
                    if (++length > kLongest) return false;
                    code = word >> (32 - length);
                    steps += 8;
                } while (static_cast<std::int32_t>(code) > last(length));
                if (!value_of()) return false;
                bit = length + 1;
                steps += 6;
            }
        } else if (bit == 32) {  // one bit here, the others in the next word
            const auto top = word << 31;
            if (!next_word()) return false;
            code = (top | word >> 1) >> 27;
            value = table[code];
            bit = table[32 + code];
            steps = 18;
            if (value == kLong) {
                const auto both = top | word >> 1;
                steps += 3;
                length = 5;
                do {
                    if (++length > kLongest) return false;
                    code = both >> (32 - length);
                    steps += 6;
                } while (static_cast<std::int32_t>(code) > last(length));
                if (!value_of()) return false;
                bit = length;
                steps += 7;
            }
        } else {
            value = table[code];
            steps = 15;
            const auto end = bit + table[32 + code];
            if (value != kLong) steps += 2;
            if (value != kLong && end <= 33) {
                bit = end;
                steps += 2;
            } else {
                const auto left = 33 - bit;
                code = word & ((1u << left) - 1);
                if (!next_word()) return false;
                code = code << 1 | word >> 31;
                length = left + 1;
                bit = 2;
                steps += 19;
                while (static_cast<std::int32_t>(code) > last(length)) {
                    if (++length > kLongest) return false;
                    code = code << 1 | (std::rotl(word, static_cast<int>(bit)) & 1);
                    ++bit;
                    steps += 8;
                }
                if (!value_of()) return false;
                steps += 6;
            }
        }

        const auto size = value & 15, run = value >> 4;
        steps += 3;
        if (size) {
            place += run;
            if (place > 63) return false;
            const auto left = 33 - bit;
            std::uint32_t bits;
            steps += 5;
            if (size <= left) {
                bits = word << (bit - 1) >> (32 - size);
                bit += size;
                steps += 5;
            } else {
                const auto high = bit == 33 ? 0 : word << (bit - 1);
                if (!next_word()) return false;
                bits = (high + (bit == 1 ? 0 : word >> left)) >> (32 - size);
                bit = size - left + 1;
                steps += 9;
            }
            steps += 4;
            if (!(bits >> (size - 1))) {  // negative
                bits += (~0u << size) + 1;
                steps += 3;
            }
            const auto to = 2u * tables.zigzag[place];
            if (to > 126) return false;
            out[to] = static_cast<std::uint8_t>(bits >> 8);
            out[to + 1] = static_cast<std::uint8_t>(bits);
            steps += 4;
        } else if (run != 15) {
            codes = now;
            count += steps + 2;
            return true;
        } else {
            place += 15;
            steps += 3;
        }
        ++place;
        steps += 3;
        codes = now;
        count += steps;
        if (place >= 64) return true;
    }
    return false;
}

#if EZY_THP
namespace {

using Pair = __m128;  // in the two low lanes, the first one lowest

EZY_FMA inline Pair add(Pair a, Pair b) { return _mm_add_ps(a, b); }
EZY_FMA inline Pair sub(Pair a, Pair b) { return _mm_sub_ps(a, b); }
EZY_FMA inline Pair mul(Pair a, Pair b) { return _mm_mul_ps(a, b); }
// a * c + b, a * c - b and -(a * c - b), rounded once; the last changes sign after that.
EZY_FMA inline Pair madd(Pair a, Pair c, Pair b) { return _mm_fmadd_ps(a, c, b); }
EZY_FMA inline Pair msub(Pair a, Pair c, Pair b) { return _mm_fmsub_ps(a, c, b); }
EZY_FMA inline Pair nmsub(Pair a, Pair c, Pair b) { return _mm_xor_ps(_mm_fmsub_ps(a, c, b), _mm_set1_ps(-0.0f)); }
EZY_FMA inline Pair second(Pair a) { return _mm_shuffle_ps(a, a, 0xF5); }
EZY_FMA inline Pair merge00(Pair a, Pair b) { return _mm_unpacklo_ps(a, b); }
EZY_FMA inline Pair merge01(Pair a, Pair b) { return _mm_move_ss(b, a); }
EZY_FMA inline Pair merge11(Pair a, Pair b) { return _mm_unpacklo_ps(second(a), second(b)); }
EZY_FMA inline Pair swapped(Pair a) { return _mm_shuffle_ps(a, a, 0xB1); }

EZY_FMA inline Pair load(const std::uint8_t* from) {
    const auto order = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, -1, -1, -1, -1, -1, -1, -1, -1);
    return _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(from)), order));
}
EZY_FMA inline void store(std::uint8_t* to, Pair v) {
    const auto order = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, -1, -1, -1, -1, -1, -1, -1, -1);
    _mm_storel_epi64(reinterpret_cast<__m128i*>(to), _mm_shuffle_epi8(_mm_castps_si128(v), order));
}
EZY_FMA inline Pair load_integers(const std::uint8_t* from, Pair scale) {
    int raw;
    std::memcpy(&raw, from, 4);
    const auto order = _mm_setr_epi8(-1, -1, 1, 0, -1, -1, 3, 2, -1, -1, -1, -1, -1, -1, -1, -1);
    const auto v = _mm_srai_epi32(_mm_shuffle_epi8(_mm_cvtsi32_si128(raw), order), 16);
    return mul(_mm_cvtepi32_ps(v), scale);
}
EZY_FMA inline void store_pixels(std::uint8_t* to, Pair v, Pair scale) {
    v = _mm_min_ps(_mm_max_ps(mul(v, scale), _mm_setzero_ps()), _mm_set1_ps(255.0f));
    const auto lanes = _mm_cvtsi128_si64(_mm_cvttps_epi32(v));
    to[0] = static_cast<std::uint8_t>(lanes);
    to[1] = static_cast<std::uint8_t>(lanes >> 32);
}

// Zero, or so far from both ends of a single's range that no sum or product here gets there.
bool plain(float v) {
    const auto size = std::fabs(v);
    return size == 0.0f || (size > 0x1p-40f && size < 0x1p40f);
}
EZY_FMA bool all_plain(const std::uint8_t* floats, unsigned stride, unsigned rows, unsigned pairs) {
    const auto low = _mm_set1_ps(0x1p-40f), high = _mm_set1_ps(0x1p40f), zero = _mm_setzero_ps();
    auto good = _mm_castsi128_ps(_mm_set1_epi32(-1));
    for (unsigned row = 0; row < rows; ++row) {
        for (unsigned i = 0; i < pairs; ++i) {
            const auto v = _mm_andnot_ps(_mm_set1_ps(-0.0f), load(floats + row * stride + 8 * i));
            good = _mm_and_ps(good, _mm_or_ps(_mm_cmpeq_ps(v, zero), _mm_and_ps(_mm_cmpgt_ps(v, low), _mm_cmplt_ps(v, high))));
        }
    }
    return _mm_movemask_ps(good) == 15;
}
bool all_plain(const Constants& constants, float scale) {
    for (const float c : constants)
        if (!plain(c)) return false;
    return plain(scale);
}

}  // namespace

// The names are the registers'.
EZY_FMA unsigned transform_rows(const std::uint8_t* in, const std::uint8_t* factors, std::uint8_t* out, unsigned rows,
                                const Constants& constants, float scale) {
    if (!all_plain(constants, scale) || !all_plain(factors, 32, rows, 4)) return 0;
    const auto f26 = _mm_set1_ps(constants[1]), f27 = _mm_set1_ps(constants[2]), f28 = _mm_set1_ps(constants[3]),
               f29 = _mm_set1_ps(constants[4]), unit = _mm_set1_ps(scale);
    unsigned count = 8;
    for (unsigned row = 0; row < rows; ++row, in += 16, factors += 32, out += 32) {
        std::uint16_t c1;
        std::uint32_t c23;
        std::uint64_t c4567;
        std::memcpy(&c1, in + 2, 2), std::memcpy(&c23, in + 4, 4), std::memcpy(&c4567, in + 8, 8);
        const auto f10 = mul(load_integers(in, unit), load(factors));
        const bool last = row + 1 == rows;
        if (c4567) {
            const auto f9 = mul(load_integers(in + 4, unit), load(factors + 8));
            const auto p2 = load_integers(in + 8, unit), q2 = load(factors + 16), p3 = load_integers(in + 12, unit), q3 = load(factors + 24);
            const auto even = merge01(f10, f9), odd = merge01(f9, f10);
            const auto a = madd(p2, q2, even), b = nmsub(p2, q2, even), c = madd(p3, q3, odd), d = nmsub(p3, q3, odd);
            const auto f0 = add(a, c), f8 = mul(sub(d, b), f28), f2 = msub(d, f29, c), f3 = sub(a, c);
            const auto f6 = sub(nmsub(b, f26, f8), f0), f5 = madd(f3, f29, f6), f4 = sub(msub(d, f27, f8), f5);
            const auto f1 = merge00(f0, add(b, f2)), r2 = merge00(sub(b, f2), f3), f7 = merge11(f0, f6), r4 = merge11(f5, f4);
            store(out, add(f1, f7));
            store(out + 8, sub(r2, r4));
            store(out + 16, swapped(add(r2, r4)));
            store(out + 24, swapped(sub(f1, f7)));
            count += 50;
        } else if (c23) {
            const auto f1 = mul(load_integers(in + 4, unit), load(factors + 8));
            const auto f3 = sub(f10, f1), f2 = add(f10, f1), f8 = mul(f3, f28);
            const auto f6 = sub(nmsub(f1, f26, f8), f2), f4 = merge00(f2, madd(f1, f29, f3)), f5 = merge00(nmsub(f1, f29, f2), f3);
            const auto r8 = msub(f3, f29, f6), r2 = merge11(f2, f6), f7 = sub(nmsub(f10, f27, f8), r8), r3 = merge11(r8, f7);
            store(out, add(f4, r2));
            store(out + 8, add(f5, r3));
            store(out + 16, swapped(sub(f5, r3)));
            store(out + 24, swapped(sub(f4, r2)));
            count += 42 + last;
        } else if (c1) {
            const auto f2 = msub(f10, f28, f10), f9 = merge00(f10, f10), f3 = msub(f10, f29, f2), f5 = merge11(f10, f2);
            const auto f6 = merge11(f3, nmsub(f10, sub(f28, f27), f3));
            store(out, add(f9, f5));
            store(out + 8, add(f9, f6));
            store(out + 16, swapped(sub(f9, f6)));
            store(out + 24, swapped(sub(f9, f5)));
            count += 37 + last;
        } else {
            const auto f0 = merge00(f10, f10);
            for (unsigned i = 0; i < 4; ++i) store(out + 8 * i, f0);
            count += last ? 15 : 22;
        }
    }
    return count;
}

EZY_FMA unsigned transform_columns(const std::uint8_t* in, std::uint8_t* top, std::uint8_t* bottom, unsigned pairs,
                                   const Constants& constants, float scale) {
    if (!all_plain(constants, scale) || !all_plain(in, 32, 8, pairs)) return 0;
    const auto f25 = _mm_set1_ps(constants[0]), f26 = _mm_set1_ps(constants[1]), f27 = _mm_set1_ps(constants[2]),
               f28 = _mm_set1_ps(constants[3]), f29 = _mm_set1_ps(constants[4]), unit = _mm_set1_ps(scale);
    for (unsigned i = 0; i < pairs; ++i, in += 8, top += 2, bottom += 2) {
        const auto v0 = load(in), v1 = load(in + 32), v2 = load(in + 64), v3 = load(in + 96), v4 = load(in + 128), v5 = load(in + 160),
                   v6 = load(in + 192), v7 = load(in + 224);
        const auto e0 = add(add(v0, v4), f25), e1 = add(sub(v0, v4), f25), e2 = add(v2, v6), e3 = msub(sub(v2, v6), f29, e2);
        const auto f0 = add(e0, e2), f3 = sub(e0, e2), f1 = add(e1, e3), f2 = sub(e1, e3);
        const auto o0 = add(v5, v3), o1 = add(v1, v7), o2 = sub(v5, v3), o3 = sub(v1, v7);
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
    return 54 * (pairs - 1) + 37;
}
#else
unsigned transform_rows(const std::uint8_t*, const std::uint8_t*, std::uint8_t*, unsigned, const Constants&, float) { return 0; }
unsigned transform_columns(const std::uint8_t*, std::uint8_t*, std::uint8_t*, unsigned, const Constants&, float) { return 0; }
#endif

}  // namespace ezy::gc::thp
