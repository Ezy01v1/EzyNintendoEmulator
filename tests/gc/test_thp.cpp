#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <random>
#include <vector>

#include "gc/gekko/thp.hpp"
#include "jit/ir.hpp"

namespace thp = ezy::gc::thp;

namespace {
constexpr double kPi = std::numbers::pi;
void put_float(std::uint8_t* to, float v) {
    const auto bits = std::bit_cast<std::uint32_t>(v);
    for (int i = 0; i < 4; ++i) to[i] = static_cast<std::uint8_t>(bits >> (24 - 8 * i));
}
const thp::Constants kConstants{1024.0f + 4.0f, -2.613125930f, 1.082392200f, 1.847759065f, 1.414213562f};
// What the library scales the quantization table by.
double factor(int i) { return i == 0 ? 1.0 : std::cos(i * kPi / 16) * std::numbers::sqrt2; }
}  // namespace

TEST_CASE("The video library's transform is an inverse cosine transform") {
    if (!ezy::jit::host_has_fma()) return;
    std::mt19937 rng(3);
    for (int round = 0; round < 200; ++round) {
        CAPTURE(round);
        std::array<int, 64> coefficients{};
        // Few of them, as in a video, so that the short ways are taken too.
        for (int n = 1 + static_cast<int>(rng() % 12); n > 0; --n) coefficients[rng() % (round % 2 ? 64 : 20)] = static_cast<int>(rng() % 120) - 60;
        // With nothing after the second of a row, the library itself is a little wrong in two columns:
        // it takes a sign the other way round. The same error is here (not tested).
        for (std::size_t i = 0; i < 64; i += 8)
            if (coefficients[i + 1] && !coefficients[i + 2]) coefficients[i + 2] = 8;
        std::array<std::uint8_t, 128> in{};
        std::array<std::uint8_t, 256> factors{}, middle{};
        for (std::size_t i = 0; i < 64; ++i) {
            in[2 * i] = static_cast<std::uint8_t>(coefficients[i] >> 8), in[2 * i + 1] = static_cast<std::uint8_t>(coefficients[i]);
            put_float(&factors[4 * i], static_cast<float>(factor(static_cast<int>(i / 8)) * factor(static_cast<int>(i % 8))));
        }
        std::array<std::uint8_t, 64> pixels{};
        CHECK(thp::transform_rows(in.data(), factors.data(), middle.data(), 8, kConstants, 1.0f) > 100);
        CHECK(thp::transform_columns(middle.data(), pixels.data(), pixels.data() + 32, 4, kConstants, 0.125f) == 54 * 3 + 37);
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                double sum = 128.5;
                for (int v = 0; v < 8; ++v)
                    for (int u = 0; u < 8; ++u)
                        sum += coefficients[static_cast<std::size_t>(8 * v + u)] / 8.0 * (u ? std::numbers::sqrt2 : 1) * (v ? std::numbers::sqrt2 : 1) *
                               std::cos((2 * x + 1) * u * kPi / 16) * std::cos((2 * y + 1) * v * kPi / 16);
                const double wanted = std::clamp(std::floor(sum), 0.0, 255.0);
                CHECK(std::abs(pixels[static_cast<std::size_t>(8 * y + x)] - wanted) <= 1);
            }
        }
    }
    // Numbers near the ends of a single's range are not for it.
    std::array<std::uint8_t, 256> floats{};
    put_float(floats.data() + 40, 1e-39f);
    std::array<std::uint8_t, 64> pixels{};
    pixels[9] = 7;
    CHECK(thp::transform_columns(floats.data(), pixels.data(), pixels.data() + 32, 4, kConstants, 1.0f) == 0);
    CHECK(pixels[9] == 7);
}

TEST_CASE("The video library's codes are read as they were written, across words and pages") {
    // Lengths 2, 3, 3, 4, 6, 6, 9: a canonical code. A value is a run of zeros and a size in bits.
    constexpr std::array<unsigned, 7> kLengths{2, 3, 3, 4, 6, 6, 9};
    constexpr std::array<std::uint8_t, 7> kValues{0x01, 0x00, 0x13, 0x25, 0x0A, 0xF0, 0x37};
    std::array<std::uint32_t, 7> codes{};
    std::array<std::uint8_t, thp::kTableBytes> table{};
    std::array<std::uint8_t, 256> values{};
    std::array<std::uint8_t, thp::kZigzagBytes> zigzag{};
    const auto put = [&](std::size_t at, std::uint32_t v) { for (std::size_t i = 0; i < 4; ++i) table[at + i] = static_cast<std::uint8_t>(v >> (24 - 8 * i)); };
    for (std::size_t i = 0; i < 64; ++i) zigzag[i] = static_cast<std::uint8_t>(i * 37 % 64);
    std::fill_n(table.begin(), 64, std::uint8_t{255});
    std::uint32_t code = 0;
    std::size_t k = 0;
    for (unsigned length = 1; length <= 16; ++length, code <<= 1) {
        const auto first = code, start = static_cast<std::uint32_t>(k);
        for (; k < kLengths.size() && kLengths[k] == length; ++k, ++code) {
            codes[k] = code;
            values[k] = kValues[k];
            for (std::uint32_t i = 0; length <= 5 && i < 1u << (5 - length); ++i) {
                table[(code << (5 - length)) + i] = kValues[k];
                table[32 + (code << (5 - length)) + i] = static_cast<std::uint8_t>(length);
            }
        }
        put(68 + 4 * length, code == first ? ~0u : code - 1);
        put(140 + 4 * length, start - first);
    }
    for (unsigned seed = 1; seed <= 500; ++seed) {
        CAPTURE(seed);
        std::mt19937 rng(seed);
        std::vector<bool> bits(rng() % 32);
        const auto write = [&](std::uint32_t v, unsigned n) { while (n--) bits.push_back((v >> n & 1) != 0); };
        std::array<int, 64> wanted{};
        const auto start = static_cast<std::uint32_t>(bits.size()) + 1;
        std::uint32_t place = 1;
        while (place < 64) {
            const auto i = rng() % kValues.size();
            const unsigned run = kValues[i] >> 4, size = kValues[i] & 15;
            if (size ? place + run > 63 : kValues[i] == 0xF0 && place + 16 > 64) continue;
            write(codes[i], kLengths[i]);
            if (kValues[i] == 0) break;
            place += run;
            if (size) {
                const int magnitude = (1 << (size - 1)) + static_cast<int>(rng() % (1u << (size - 1)));
                const bool negative = rng() & 1;
                write(static_cast<std::uint32_t>(negative ? (1 << size) - 1 - magnitude : magnitude), size);
                wanted[zigzag[place]] = negative ? -magnitude : magnitude;
            }
            ++place;
        }
        // It starts near the end of a page, and only the next one can be found.
        std::vector<std::uint8_t> memory(8192);
        const std::uint32_t base = 4096 - 4 * (1 + rng() % 3);
        for (std::size_t i = 0; i < bits.size(); ++i) if (bits[i]) memory[base + i / 8] |= static_cast<std::uint8_t>(128 >> i % 8);
        const auto word = [&](std::uint32_t at) { return std::uint32_t{memory[at]} << 24 | memory[at + 1] << 16 | memory[at + 2] << 8 | memory[at + 3]; };
        const auto find = [](void* owner, std::uint32_t page) -> const std::uint8_t* { return page < 8192 ? static_cast<std::vector<std::uint8_t>*>(owner)->data() + page : nullptr; };
        std::array<std::uint8_t, 128> out{};
        thp::Codes at{.word = word(base), .bit = start, .at = base, .place = 1};
        bool ended = false;
        unsigned count = 0;
        // In pieces: each goes on from where the last one stopped.
        for (int i = 0; i < 2000 && !ended; ++i) {
            ended = thp::read_codes(at, {table.data(), values.data(), zigzag.data()}, out.data(), find, &memory, 1 + rng() % 200, count);
            CHECK(count > 0);
        }
        REQUIRE(ended);
        CHECK(8 * (at.at - base) + at.bit - 1 == bits.size());
        for (std::size_t i = 0; i < 64; ++i) CHECK(static_cast<std::int16_t>(out[2 * i] << 8 | out[2 * i + 1]) == wanted[i]);
    }
}

TEST_CASE("Other code is not taken for the video library's") {
    std::vector<std::uint8_t> ram(0x1000);
    const std::array<std::uint8_t, 4> first{0xE1, 0x43, 0x50, 0x00};
    std::copy(first.begin(), first.end(), ram.begin() + 0x100);
    std::copy(first.begin(), first.end(), ram.end() - 4);
    CHECK(thp::loop_at(ram, 0x100) == thp::Loop::None);
    CHECK(thp::loop_at(ram, 0xFFC) == thp::Loop::None);
    CHECK(thp::loop_at(ram, 0xFFE) == thp::Loop::None);
}
