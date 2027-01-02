#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <random>
#include <utility>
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
        thp::Factors prepared;
        REQUIRE(prepared.load(factors.data()));
        const auto count = thp::transform(thp::Which::Transform, in.data(), prepared, middle.data(), pixels.data(), pixels.data() + 32, kConstants, 1.0f, 0.125f);
        CHECK(count > 400);
        CHECK(count < 700);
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
    std::array<std::uint8_t, 128> in{};
    std::array<std::uint8_t, 256> floats{}, middle{};
    for (std::size_t i = 0; i < 64; ++i) put_float(&floats[4 * i], i == 10 ? 1e-39f : 1.0f);
    thp::Factors prepared;
    CHECK(!prepared.load(floats.data()));
    std::array<std::uint8_t, 64> pixels{};
    pixels[9] = 7;
    CHECK(thp::transform(thp::Which::Transform, in.data(), prepared, middle.data(), pixels.data(), pixels.data() + 32, kConstants, 1.0f, 1.0f) == 0);
    CHECK(pixels[9] == 7);
    put_float(&floats[40], 1.0f);
    CHECK(prepared.load(floats.data()));
}

TEST_CASE("The video library's codes are read as they were written, across words") {
    // Lengths 2, 3, 3, 4, 6, 6, 9: a canonical code. A value is a run of zeros and a size in bits.
    constexpr std::array<unsigned, 7> kLengths{2, 3, 3, 4, 6, 6, 9};
    constexpr std::array<std::uint8_t, 7> kValues{0x01, 0x00, 0x13, 0x25, 0x0A, 0xF0, 0x37};
    std::array<std::uint32_t, 7> codes{};
    std::array<std::uint8_t, thp::Codebook::kTableBytes> table{};
    std::array<std::uint8_t, 256> values{};
    std::array<std::uint8_t, thp::kZigzagBytes> zigzag{};  // 0 stays first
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
    thp::Codebook book;
    REQUIRE(book.load(table.data(), values.data()));
    for (unsigned seed = 1; seed <= 500; ++seed) {
        CAPTURE(seed);
        std::mt19937 rng(seed);
        std::vector<bool> bits(rng() % 32);
        const auto write = [&](std::uint32_t v, unsigned n) { while (n--) bits.push_back((v >> n & 1) != 0); };
        std::array<int, 64> wanted{};
        const auto start = static_cast<std::uint32_t>(bits.size()) + 1;
        // First the size of the change from `kBase`, with the same table.
        constexpr int kBase = -30;
        const auto i0 = rng() % 4 ? 0u : 1u;  // 0x01 or 0x00
        write(codes[i0], kLengths[i0]);
        wanted[0] = kBase;
        if (i0 == 0) {
            const bool up = rng() & 1;
            write(up, 1);
            wanted[0] += up ? 1 : -1;
        }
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
        std::vector<std::uint8_t> memory(4 * (bits.size() / 32 + 1) + thp::kMostStream);
        for (std::size_t i = 0; i < bits.size(); ++i) if (bits[i]) memory[i / 8] |= static_cast<std::uint8_t>(128 >> i % 8);
        constexpr std::uint32_t kAt = 0x1000;
        std::array<std::uint8_t, 128> out{};
        thp::Stream at{.word = std::uint32_t{memory[0]} << 24 | memory[1] << 16 | memory[2] << 8 | memory[3], .bit = start, .at = kAt, .base = static_cast<std::uint16_t>(kBase)};
        // Each of the three takes its own time to do the same.
        const auto which = static_cast<thp::Which>(1 + seed % 3);
        REQUIRE(thp::read_block(which, at, memory.data(), book, book, zigzag.data(), out.data()) > 0);
        CHECK(8 * (at.at - kAt) + at.bit - 1 == bits.size());
        CHECK(static_cast<std::int16_t>(at.base) == wanted[0]);
        for (std::size_t i = 0; i < 64; ++i) CHECK(static_cast<std::int16_t>(out[2 * i] << 8 | out[2 * i + 1]) == wanted[i]);
    }
    // Two codes of up to 5 bits, and nothing else: no change and the end. So many instructions has the
    // library, from the first one to the last, for luminance and for the colors.
    {
        const std::uint32_t two = codes[1] << 29 | codes[1] << 26;
        std::vector<std::uint8_t> memory(thp::kMostStream);
        for (std::size_t i = 0; i < 4; ++i) memory[i] = static_cast<std::uint8_t>(two >> (24 - 8 * i));
        std::array<std::uint8_t, 128> out{};
        for (const auto& [which, count] : {std::pair{thp::Which::Luminance, 68u}, {thp::Which::Blue, 65u}, {thp::Which::Red, 65u}}) {
            thp::Stream at{.word = two, .bit = 1, .at = 0x1000, .base = 5};
            CHECK(thp::read_block(which, at, memory.data(), book, book, zigzag.data(), out.data()) == count);
            CHECK(at.bit == 7);
            CHECK(out[1] == 5);
            // Not the word that is there.
            at = {.word = two + 1, .bit = 1, .at = 0x1000, .base = 5};
            CHECK(thp::read_block(which, at, memory.data(), book, book, zigzag.data(), out.data()) == 0);
        }
    }
    // A table that says something else than the lengths.
    table[32] ^= 1;
    CHECK(!book.load(table.data(), values.data()));
}

TEST_CASE("Other code is not taken for the video library's") {
    std::vector<std::uint8_t> ram(0x1000);
    const auto put = [&](std::size_t at, std::uint32_t v) { for (std::size_t i = 0; i < 4; ++i) ram[at + i] = static_cast<std::uint8_t>(v >> (24 - 8 * i)); };
    // The start of a transform, and where it has the first load of coefficients.
    put(0x100, 0x9421FF80), put(0x100 + 4 * 26, 0xE1435000);
    put(0xFFC, 0x9421FF80);
    for (const std::size_t at : {0x100, 0xFFC, 0xFFE, 0x1000}) CHECK(thp::function_at(ram, at).which == thp::Which::None);
    // And that of its loops, from its start and from after its calls.
    put(0x200, 0x806D9E04), put(0x204, 0x809BC2A0), put(0x208, 0x4800020D);
    for (std::uint32_t at = 0; at <= 0x1000; at += 4) {
        std::size_t step = 0;
        CHECK(thp::loop_at(ram, at, step).words == 0);
    }
}
