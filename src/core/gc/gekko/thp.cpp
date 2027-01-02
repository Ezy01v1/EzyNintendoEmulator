#include "gc/gekko/thp.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <tuple>

#include "gc/gekko/known_code.hpp"

#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif

namespace ezy::gc::thp {

namespace {
std::uint32_t big32(const std::uint8_t* p) { return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3]; }
std::uint64_t big64(const std::uint8_t* p) {
#if defined(_MSC_VER)
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return _byteswap_uint64(v);
#else
    return std::uint64_t{big32(p)} << 32 | big32(p + 4);
#endif
}
// For `bytes` a multiple of 8: shorter than calling memcmp() for so few.
bool same_bytes(const std::uint8_t* a, const std::uint8_t* b, std::size_t bytes) {
#if defined(_M_X64) || defined(__x86_64__)
    auto same = _mm_set1_epi32(-1);
    std::size_t i = 0;
    for (; i + 16 <= bytes; i += 16)
        same = _mm_and_si128(same, _mm_cmpeq_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i)), _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i))));
    if (i < bytes) same = _mm_and_si128(same, _mm_cmpeq_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(a + i)), _mm_loadl_epi64(reinterpret_cast<const __m128i*>(b + i))));
    return _mm_movemask_epi8(same) == 0xFFFF;
#else
    return std::memcmp(a, b, bytes) == 0;
#endif
}

constexpr unsigned kLongest = 16, kShort = 5;  // bits of a code, and of those in the game's own table
constexpr std::uint8_t kLong = 255;            // in that table: the code is longer

// How many instructions each way through a code takes: `start` before its first branch, and the rest
// from there on. The function for luminance keeps the word it reads in registers; the other ones, and
// the first code of each block, in memory.
struct Steps {
    unsigned start, quick;                            // a code of up to 5 bits, whole in the word
    unsigned slow, next_word, slow_end, crossed_end;  // a longer one, bit by bit
    unsigned empty, empty_slow, empty_end;            // nothing left in the word
    unsigned one, one_slow, one_end;                  // one bit left
    unsigned few, few_known, few_fits, few_slow, few_end;  // two to four
    unsigned fits, crosses;                           // the number after the code, in the word or not
};
constexpr Steps kLuminance{4, 6, 10, 11, 7, 8, 12, 13, 6, 14, 17, 7, 11, 2, 2, 19, 6, 24, 28};
constexpr Steps kChroma{8, 7, 10, 12, 8, 9, 15, 14, 10, 17, 19, 8, 11, 3, 2, 20, 7, 27, 32};
constexpr Steps kFirstCode{0, 7, 10, 12, 8, 9, 15, 14, 10, 17, 19, 8, 11, 3, 2, 21, 7, 17, 22};

// The same by the bits left in the word and the length, and the bits left afterwards.
struct Cost {
    std::uint8_t instructions = 0, left = 0;
};
struct Costs {
    std::array<std::array<Cost, 32>, 33> code{}, number{};
};
constexpr Costs costs_of(const Steps& s) {
    Costs costs;
    for (unsigned had = 0; had <= 32; ++had) {
        for (unsigned length = 1; length <= kLongest; ++length) {
            unsigned n = s.start;
            if (had >= kShort) {
                if (length <= kShort) n += s.quick;
                else if (length <= had) n += s.slow + 11 * (length - 6) + 8 + s.slow_end;
                else n += s.slow + 11 * (had - 5) + s.next_word + 8 * (length - had - 1) + s.crossed_end;
            } else if (had >= 2) {
                n += s.few + (length <= had ? s.few_known + s.few_fits : s.few_slow + 8 * (length - had - 1) + s.few_end);
            } else if (length <= kShort) {
                n += had ? s.one : s.empty;
            } else {
                n += had ? s.one_slow + 6 * (length - 5) + s.one_end : s.empty_slow + 8 * (length - 5) + s.empty_end;
            }
            const auto left = static_cast<std::uint8_t>(length <= had ? had - length : had + 32 - length);
            // With one bit left it always enters the next word, even if that bit was the whole code.
            costs.code[had][length] = {static_cast<std::uint8_t>(n), had == 1 && length == 1 ? std::uint8_t{32} : left};
            costs.number[had][length] = {static_cast<std::uint8_t>(length <= had ? s.fits : s.crosses), left};
        }
    }
    return costs;
}

}  // namespace

Codebook::Entry Codebook::find(std::uint32_t bits, unsigned first, unsigned last) const {
    // The first length whose largest code is not below these bits.
    for (auto length = first; length <= last; ++length) {
        const auto code = bits >> (kLongest - length);
        if (static_cast<std::int32_t>(code) > static_cast<std::int32_t>(big32(table_.data() + 68 + 4 * length))) continue;
        const auto i = code + big32(table_.data() + 140 + 4 * length);
        return i < kValues ? Entry{values_[i], static_cast<std::uint8_t>(length)} : Entry{};
    }
    return {};
}

bool Codebook::load(const std::uint8_t* table, const std::uint8_t* values) {
    if (same_bytes(table, table_.data(), kTableBytes) && same_bytes(values, values_.data(), kValues)) return good_;
    std::memcpy(table_.data(), table, kTableBytes);
    std::memcpy(values_.data(), values, kValues);
    good_ = true;
    for (std::uint32_t i = 0; i < direct_.size(); ++i) {
        const auto bits = i << (kLongest - kDirectBits), quick = i >> (kDirectBits - kShort);
        direct_[i] = find(bits, 1, kDirectBits);
        // The game goes by its table or by the lengths: both have to say the same.
        const bool is_short = direct_[i].length != 0 && direct_[i].length <= kShort;
        good_ = good_ && (table[quick] != kLong) == is_short &&
                (!is_short || (table[quick] == direct_[i].value && table[32 + quick] == direct_[i].length));
    }
    return good_;
}

struct BlockReader {
    const std::uint8_t* bytes;
    std::uint32_t place;  // in bits
    std::uint32_t left;   // of the word being read
    unsigned count = 0;
    // The next bits, from the highest on, how many of them are there and where the others are.
    std::uint64_t next = big64(bytes) << place;
    std::uint32_t ready = 64 - place;
    const std::uint8_t* from = bytes + 8;

    void skip(std::uint32_t bits) { next <<= bits, ready -= bits, place += bits; }

    // Gives the value, or 256. At least 31 bits are ready afterwards besides the code's.
    std::uint32_t code(const Codebook& book, const Costs& costs, const Steps& steps) {
        if (ready < 32) {
            next |= std::uint64_t{big32(from)} << (32 - ready);
            from += 4, ready += 32;
        }
        auto entry = book.direct_[next >> (64 - Codebook::kDirectBits)];
        if (!entry.length) {
            entry = book.find(static_cast<std::uint32_t>(next >> (64 - kLongest)), Codebook::kDirectBits + 1, kLongest);
            if (!entry.length) return 256;
        }
        const std::uint32_t length = entry.length;
        if (left - 2 < kShort - 2 && length > left) {
            // The game looks these up with the top of the same word after them.
            const auto word = big32(bytes + 4 * ((place + left) / 32 - 1));
            if (book.table_[std::rotl(word, static_cast<int>(kShort - left)) & 31] != kLong) count += steps.few_known;
        }
        const auto cost = costs.code[left][length];
        count += cost.instructions, left = cost.left;
        skip(length);
        return entry.value;
    }
    // The number of `size` bits after it, from 1 to 15.
    std::uint32_t number(std::uint32_t size, const Costs& costs, unsigned negative) {
        const auto bits = static_cast<std::uint32_t>(next >> (64 - size));
        const auto below = static_cast<std::uint32_t>(next >> 63) - 1;  // all ones if negative
        const auto cost = costs.number[left][size];
        count += cost.instructions + (below & negative), left = cost.left;
        skip(size);
        return bits - (below & ((1u << size) - 1));
    }
};

namespace {

// If the `words` instructions at `code` are those of `hash`, where their variables are. Each game has
// them elsewhere, so the hash leaves out their addresses: those from r2, r13 or a register of `bases`.
bool known_code(const std::uint8_t* code, std::uint32_t words, std::uint64_t hash, std::uint32_t bases, Function& found) {
    std::array<std::uint8_t, 0x688> same;
    if (4 * words > same.size()) return false;
    std::memcpy(same.data(), code, 4 * words);
    std::array<std::int32_t, std::tuple_size_v<decltype(found.variables)>> places{};
    std::array<std::uint32_t, places.size()> from{};
    std::size_t variables = 0;
    std::uint32_t upper = 0, upper_register = 0;
    for (std::uint32_t i = 0; i < words; ++i) {
        const auto word = big32(code + 4 * i);
        const auto opcode = word >> 26, d = word >> 21 & 31, a = word >> 16 & 31;
        const auto low = static_cast<std::int16_t>(word);
        if (opcode == 15 && a == 0) {  // lis, and the addi that goes with it
            upper = word << 16, upper_register = d;
        } else if (opcode == 14 && a == d && d == upper_register && d) {
            found.table = upper + static_cast<std::uint32_t>(std::int32_t{low});
            upper_register = 0;
        } else if (opcode >= 32 && opcode < 56 && (a == 2 || a == 13)) {
            if (variables < places.size()) places[variables] = low, from[variables++] = a;
        } else if (opcode < 32 || opcode >= 56 || !(bases >> a & 1)) {
            continue;
        }
        same[4 * i + 2] = same[4 * i + 3] = 0;
    }
    if (code_hash(same.data(), words) != hash) return false;
    for (const std::uint32_t base : {2u, 13u}) {
        std::int32_t least = 0x8000, most = -0x8000;
        for (std::size_t i = 0; i < variables; ++i)
            if (from[i] == base) least = std::min(least, places[i]), most = std::max(most, places[i]);
        if (least > most) continue;
        (base == 2 ? found.near2 : found.near13) = {.start = least, .bytes = static_cast<std::uint32_t>(most - least) + 4};
        for (std::size_t i = 0; i < variables; ++i)
            if (from[i] == base) found.variables[i] = static_cast<std::uint16_t>(places[i] - least);
    }
    return true;
}

}  // namespace

Function function_at(std::span<const std::uint8_t> ram, std::size_t at) {
    struct Known {
        Which which;
        std::uint32_t first, place, second, words;  // one more instruction, to tell others apart soon
        std::uint64_t hash;
    };
    // stwu r1; psq_l f10,0(r3),0,qr5 or dcbz r0,r4
    static constexpr std::array<Known, 5> kKnown{{{Which::Transform, 0x9421FF80, 26, 0xE1435000, 0x48C / 4, 0xD4745F4C4078869E},
                                                  {Which::LowerTransform, 0x9421FF80, 26, 0xE1435000, 0x494 / 4, 0xA869A8F6793CB500},
                                                  {Which::Luminance, 0x9421FFE0, 5, 0x7C0027EC, 0x65C / 4, 0xF6D82688E8C42657},
                                                  {Which::Blue, 0x9421FFE0, 4, 0x7C0027EC, 0x688 / 4, 0x7D0C1EB360E66036},
                                                  {Which::Red, 0x9421FFE0, 4, 0x7C0027EC, 0x688 / 4, 0x1100EA602D9A8148}}};
    if (at >= ram.size() || ram.size() - at < 4) return {};
    const auto* code = ram.data() + at;
    for (const auto& known : kKnown) {
        if (big32(code) != known.first || (ram.size() - at) / 4 < known.words || big32(code + 4 * known.place) != known.second) continue;
        Function found{.which = known.which, .at = static_cast<std::uint32_t>(at), .bytes = 4 * known.words};
        if (known_code(code, known.words, known.hash, 0, found)) return found;
    }
    return {};
}

namespace {
Loop body_at(std::span<const std::uint8_t> ram, std::size_t at) {
    struct Known {
        std::uint32_t bases;
        std::uint64_t hash;
        Loop loop;
    };
    // For pictures 512 and 640 wide, and for the others.
    static const std::array<Known, 3> kKnown{{
        {1u << 26 | 1u << 28, 0xF0DEBB16E39C9386, {.words = 96, .number = 25, .place = 24, .width = 29, .half = 31, .coefficients = 27, .pictures = 30, .counting = 5}},
        {1u << 26 | 1u << 28, 0xE56FF4AAB7063AB5, {.words = 97, .number = 25, .place = 24, .width = 29, .half = 31, .coefficients = 27, .pictures = 30, .counting = 7}},
        {1u << 27 | 1u << 29, 0xE9EA178F7F488D8D, {.words = 97, .number = 26, .place = 25, .width = 24, .half = 31, .coefficients = 28, .pictures = 30, .counting = 7}},
    }};
    // lwz r3,(r13); lwz r4,(r26 or r27); bl
    if (at >= ram.size() || ram.size() - at < 12) return {};
    const auto* code = ram.data() + at;
    if (big32(code) >> 16 != 0x806D || (big32(code + 4) >> 16 != 0x809A && big32(code + 4) >> 16 != 0x809B) || big32(code + 8) >> 26 != 18) return {};
    for (const auto& known : kKnown) {
        auto loop = known.loop;
        if ((ram.size() - at) / 4 < loop.words || !known_code(code, loop.words, known.hash, known.bases, loop.variables)) continue;
        // The functions it calls, by its branches there.
        const auto called = [&](std::uint32_t word) { return function_at(ram, at + 4 * word + static_cast<std::size_t>(static_cast<std::int32_t>(big32(code + 4 * word) << 6) >> 6 & ~3)); };
        loop.luminance = called(2), loop.blue = called(14), loop.red = called(17);
        loop.upper = called(29), loop.lower = called(35);
        if (loop.luminance.which == Which::Luminance && loop.blue.which == Which::Blue && loop.red.which == Which::Red &&
            loop.upper.which == Which::Transform && loop.lower.which == Which::LowerTransform) {
            loop.body = static_cast<std::uint32_t>(at);
            return loop;
        }
    }
    return {};
}
}  // namespace

Loop loop_at(std::span<const std::uint8_t> ram, std::size_t at, std::size_t& step) {
    for (step = 0; step <= kSteps.size() && 4 * start_of(step) <= at; ++step)
        if (const auto loop = body_at(ram, at - 4 * start_of(step)); loop.words) return loop;
    return {};
}

unsigned read_block(Which which, Stream& stream, const std::uint8_t* bytes, const Codebook& first, const Codebook& others,
                    const std::uint8_t* zigzag, std::uint8_t* out) {
    static constexpr auto kFirstCosts = costs_of(kFirstCode), kLuminanceCosts = costs_of(kLuminance), kChromaCosts = costs_of(kChroma);
    const bool luminance = which == Which::Luminance;
    // The word may be another one than the stream has now.
    if (stream.bit - 1 > 32 || stream.word != big32(bytes)) return 0;
    BlockReader reader{.bytes = bytes, .place = stream.bit - 1, .left = 33 - stream.bit};
    const auto size = reader.code(first, kFirstCosts, kFirstCode);
    if (size > 15) return 0;
    const auto base = static_cast<std::uint16_t>(stream.base + (size ? reader.number(size, kFirstCosts, 5) : 0));
    std::memset(out, 0, kBlockBytes);
    const auto put = [&](std::uint32_t place, std::uint32_t v) { out[2 * place] = static_cast<std::uint8_t>(v >> 8), out[2 * place + 1] = static_cast<std::uint8_t>(v); };
    put(0, base);

    const auto& costs = luminance ? kLuminanceCosts : kChromaCosts;
    const auto& steps = luminance ? kLuminance : kChroma;
    for (std::uint32_t place = 1; place < 64; ++place) {
        const auto value = reader.code(others, costs, steps);
        const auto bits = value & 15, run = value >> 4;
        place += run;
        if (bits) {
            if (place > 63) return 0;
            put(zigzag[place] & 63u, reader.number(bits, costs, 3));
        } else if (run == 15) {
            reader.count += 9;
        } else {
            if (value > 255) return 0;
            reader.count += 5;  // the end of the block
            break;
        }
    }
    const auto entered = (reader.place + reader.left) / 32 - 1;
    stream = {.word = big32(bytes + 4 * entered), .bit = 33 - reader.left, .at = stream.at + 4 * entered, .base = base};
    // Before the first code, around its number and after the block.
    return reader.count + 7 + 2 + (luminance ? 14 + 15 + 8 : 13 + 11 + 5);
}

}  // namespace ezy::gc::thp
