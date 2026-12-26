#include "gc/gx/xxh64.hpp"

#include <array>
#include <bit>
#include <cstddef>

namespace ezy::gc::gx {
namespace {

constexpr std::uint64_t kPrime1 = 0x9E3779B185EBCA87ull, kPrime2 = 0xC2B2AE3D27D4EB4Full, kPrime3 = 0x165667B19E3779F9ull,
                        kPrime4 = 0x85EBCA77C2B2AE63ull, kPrime5 = 0x27D4EB2F165667C5ull;

// Little-endian, whatever the host is.
template <std::size_t N>
std::uint64_t load(const std::uint8_t* p) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < N; ++i) value |= std::uint64_t{p[i]} << (8 * i);
    return value;
}
std::uint64_t round(std::uint64_t acc, std::uint64_t lane) { return std::rotl(acc + lane * kPrime2, 31) * kPrime1; }

}  // namespace

std::uint64_t xxh64(std::span<const std::uint8_t> bytes) {
    const auto* p = bytes.data();
    auto left = bytes.size();
    std::uint64_t acc = kPrime5;
    if (left >= 32) {
        std::array<std::uint64_t, 4> lanes{kPrime1 + kPrime2, kPrime2, 0, 0 - kPrime1};
        for (; left >= 32; left -= 32, p += 32)
            for (std::size_t i = 0; i < 4; ++i) lanes[i] = round(lanes[i], load<8>(p + 8 * i));
        acc = std::rotl(lanes[0], 1) + std::rotl(lanes[1], 7) + std::rotl(lanes[2], 12) + std::rotl(lanes[3], 18);
        for (const auto lane : lanes) acc = (acc ^ round(0, lane)) * kPrime1 + kPrime4;
    }
    acc += bytes.size();
    for (; left >= 8; left -= 8, p += 8) acc = std::rotl(acc ^ round(0, load<8>(p)), 27) * kPrime1 + kPrime4;
    if (left >= 4) {
        acc = std::rotl(acc ^ load<4>(p) * kPrime1, 23) * kPrime2 + kPrime3;
        left -= 4, p += 4;
    }
    for (; left > 0; --left, ++p) acc = std::rotl(acc ^ *p * kPrime5, 11) * kPrime1;
    acc = (acc ^ acc >> 33) * kPrime2;
    acc = (acc ^ acc >> 29) * kPrime3;
    return acc ^ acc >> 32;
}

}  // namespace ezy::gc::gx
