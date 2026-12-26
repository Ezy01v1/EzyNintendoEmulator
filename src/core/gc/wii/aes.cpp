#include "gc/wii/aes.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace ezy::gc::wii {

namespace {

// Multiplication in the field of the cipher, by x and in general.
constexpr std::uint8_t twice(std::uint8_t a) { return static_cast<std::uint8_t>(a << 1 ^ (a & 0x80 ? 0x1B : 0)); }
constexpr std::uint8_t times(std::uint8_t a, unsigned b) {
    std::uint8_t out = 0;
    for (; b; b >>= 1, a = twice(a))
        if (b & 1) out ^= a;
    return out;
}

struct Tables {
    std::array<std::uint8_t, 256> box{}, inverse{};
    // The inverse of the substitution and of the mixing of a column, by its first byte.
    std::array<std::uint32_t, 256> column{};
};

constexpr Tables make_tables() {
    Tables t;
    // Through the powers of 3 and of its inverse.
    std::uint8_t p = 1, q = 1;
    do {
        p = static_cast<std::uint8_t>(p ^ twice(p));
        q = static_cast<std::uint8_t>(q ^ q << 1);
        q = static_cast<std::uint8_t>(q ^ q << 2);
        q = static_cast<std::uint8_t>(q ^ q << 4);
        if (q & 0x80) q ^= 0x09;
        t.box[p] = static_cast<std::uint8_t>(q ^ std::rotl(q, 1) ^ std::rotl(q, 2) ^ std::rotl(q, 3) ^ std::rotl(q, 4) ^ 0x63);
    } while (p != 1);
    t.box[0] = 0x63;
    for (unsigned i = 0; i < 256; ++i) t.inverse[t.box[i]] = static_cast<std::uint8_t>(i);
    for (unsigned i = 0; i < 256; ++i) {
        const auto s = t.inverse[i];
        t.column[i] = std::uint32_t{times(s, 14)} << 24 | std::uint32_t{times(s, 9)} << 16 | std::uint32_t{times(s, 13)} << 8 | times(s, 11);
    }
    return t;
}
constexpr Tables kTables = make_tables();

std::uint32_t load(const std::uint8_t* p) { return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3]; }

}  // namespace

Aes::Aes(const Block& key) {
    std::array<std::uint32_t, 44> words{};
    for (std::size_t i = 0; i < 4; ++i) words[i] = load(&key[4 * i]);
    const auto substitute = [](std::uint32_t w) {
        return std::uint32_t{kTables.box[w >> 24]} << 24 | std::uint32_t{kTables.box[w >> 16 & 0xFF]} << 16 |
               std::uint32_t{kTables.box[w >> 8 & 0xFF]} << 8 | kTables.box[w & 0xFF];
    };
    std::uint8_t round = 1;
    for (std::size_t i = 4; i < words.size(); ++i) {
        auto w = words[i - 1];
        if (i % 4 == 0) {
            w = substitute(std::rotl(w, 8)) ^ std::uint32_t{round} << 24;
            round = twice(round);
        }
        words[i] = words[i - 4] ^ w;
    }
    for (std::size_t r = 0; r < keys_.size(); ++r) {
        for (std::size_t c = 0; c < 4; ++c) {
            auto w = words[4 * (10 - r) + c];
            // The middle ones go through the mixing too: the tables undo it together with the bytes'.
            if (r != 0 && r != 10)
                w = kTables.column[kTables.box[w >> 24]] ^ std::rotr(kTables.column[kTables.box[w >> 16 & 0xFF]], 8) ^
                    std::rotr(kTables.column[kTables.box[w >> 8 & 0xFF]], 16) ^ std::rotr(kTables.column[kTables.box[w & 0xFF]], 24);
            keys_[r][c] = w;
        }
    }
}

void Aes::decrypt(Block iv, std::span<std::uint8_t> data) const {
    for (std::size_t at = 0; at + 16 <= data.size(); at += 16) {
        Block before;
        std::copy_n(data.begin() + static_cast<std::ptrdiff_t>(at), 16, before.begin());
        std::array<std::uint32_t, 4> s, t;
        for (std::size_t c = 0; c < 4; ++c) s[c] = load(&before[4 * c]) ^ keys_[0][c];
        for (std::size_t r = 1; r < 10; ++r) {
            for (std::size_t c = 0; c < 4; ++c)
                t[c] = kTables.column[s[c] >> 24] ^ std::rotr(kTables.column[s[(c + 3) & 3] >> 16 & 0xFF], 8) ^
                       std::rotr(kTables.column[s[(c + 2) & 3] >> 8 & 0xFF], 16) ^ std::rotr(kTables.column[s[(c + 1) & 3] & 0xFF], 24) ^ keys_[r][c];
            s = t;
        }
        for (std::size_t c = 0; c < 4; ++c) {
            const std::uint32_t w = (std::uint32_t{kTables.inverse[s[c] >> 24]} << 24 | std::uint32_t{kTables.inverse[s[(c + 3) & 3] >> 16 & 0xFF]} << 16 |
                                     std::uint32_t{kTables.inverse[s[(c + 2) & 3] >> 8 & 0xFF]} << 8 | kTables.inverse[s[(c + 1) & 3] & 0xFF]) ^ keys_[10][c];
            for (std::size_t b = 0; b < 4; ++b) data[at + 4 * c + b] = static_cast<std::uint8_t>(w >> (24 - 8 * b) ^ iv[4 * c + b]);
        }
        iv = before;
    }
}

}  // namespace ezy::gc::wii
