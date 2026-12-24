#pragma once

#include <cstdint>

namespace ezy {

// Expand IEEE binary32 to binary64 without quieting a signalling NaN.
inline std::uint64_t single_to_double(std::uint32_t word) {
    const std::uint64_t x = word;
    const std::uint32_t exp = (word >> 23) & 0xFF;
    const std::uint32_t frac = word & 0x7FFFFF;
    if (exp == 0 && frac != 0) {
        std::uint64_t e = 1023 - 126;
        std::uint64_t f = frac;
        do {
            f <<= 1;
            --e;
        } while ((f & 0x800000) == 0);
        return ((x & 0x80000000) << 32) | (e << 52) | ((f & 0x7FFFFF) << 29);
    }
    // Sign and exponent MSB copied, then three copies of the complemented MSB (a normal
    // number) or of the MSB itself (zero, infinity, NaN), then the rest of the word.
    const std::uint64_t msb = (x >> 30) & 1;
    const std::uint64_t fill = (exp != 0 && exp != 0xFF) ? (msb ^ 1) : msb;
    return ((x & 0xC0000000) << 32) | (fill * 0x3800000000000000) | ((x & 0x3FFFFFFF) << 29);
}

}  // namespace ezy
