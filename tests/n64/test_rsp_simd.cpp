#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <vector>

#include "common/state.hpp"
#include "n64/rsp_simd.hpp"
#include "n64/rsp_vector.hpp"

#if EZY_N64_RSP_SIMD
namespace {

struct Random {
    std::uint32_t state = 0x5EED1234;
    std::uint32_t next() {
        state ^= state << 13, state ^= state >> 17, state ^= state << 5;
        return state;
    }
    // Often one of the values where a sign, a carry or a clamp changes.
    std::uint16_t lane() {
        constexpr std::array<std::uint16_t, 8> edges{0, 1, 0xFFFF, 0x7FFF, 0x8000, 0x8001, 0xFFFE, 0x7FFE};
        const std::uint32_t r = next();
        return r & 0x300 ? static_cast<std::uint16_t>(r >> 12) : edges[(r >> 12) & 7];
    }
};

// What both units save, in its order.
struct State {
    std::array<std::array<std::uint16_t, 8>, 32> registers{};
    std::array<std::int64_t, 8> accumulator{};
    std::uint16_t vco = 0, vcc = 0;
    std::uint8_t vce = 0;
    std::uint16_t div_input = 0, div_output = 0;
    bool pending = false;
    template <class Ar>
    void serialize(Ar& ar) { ar(registers), ar(accumulator), ar(vco), ar(vcc), ar(vce), ar(div_input), ar(div_output), ar(pending); }

    static State random(Random& r) {
        State s;
        for (auto& reg : s.registers) for (auto& lane : reg) lane = r.lane();
        for (auto& acc : s.accumulator) {
            acc = static_cast<std::int16_t>(r.lane()) * (1LL << 32) + (std::int64_t{r.lane()} << 16) + r.lane();
        }
        s.vco = static_cast<std::uint16_t>(r.next() >> 7), s.vcc = static_cast<std::uint16_t>(r.next() >> 7);
        s.vce = static_cast<std::uint8_t>(r.next() >> 7);
        s.div_input = r.lane(), s.div_output = r.lane(), s.pending = (r.next() & 64) != 0;
        return s;
    }
};

template <class Unit>
std::vector<std::uint8_t> save(Unit& unit) {
    ezy::StateWriter writer;
    unit.serialize(writer);
    return writer.take();
}

struct Pair {
    ezy::n64::RspVector reference;
    ezy::n64::RspSimd simd;
    void load(State state) {
        const auto bytes = save(state);
        ezy::StateReader a(bytes), b(bytes);
        reference.serialize(a), simd.serialize(b);
        REQUIRE_FALSE(b.failed());
        REQUIRE(b.at_end());
        REQUIRE(save(simd) == bytes);
    }
};

}  // namespace

TEST_CASE("the SIMD vector unit computes what the reference does") {
    Random random;
    Pair units;
    for (std::uint32_t op = 0; op < 64; ++op) {
        for (std::uint32_t element = 0; element < 16; ++element) {
            for (unsigned sample = 0; sample < 60; ++sample) {
                CAPTURE(op);
                CAPTURE(element);
                CAPTURE(sample);
                units.load(State::random(random));
                // Few registers, so that the destination is often a source.
                const std::uint32_t r = random.next();
                const std::uint32_t word = 0x12U << 26 | 1U << 25 | element << 21 | ((r >> 8) & 3) << 16 | ((r >> 12) & 11) << 11 | ((r >> 16) & 3) << 6 | op;
                std::uint32_t a = 0, b = 0;
                units.reference.execute(word, a), units.simd.execute(word, b);
                REQUIRE(save(units.reference) == save(units.simd));
            }
        }
    }
}

TEST_CASE("the SIMD vector unit moves and loads and stores what the reference does") {
    Random random;
    Pair units;
    std::array<std::uint8_t, 0x1000> a{}, b{};
    for (auto& byte : a) byte = static_cast<std::uint8_t>(random.next() >> 9);
    b = a;
    for (unsigned sample = 0; sample < 40'000; ++sample) {
        if (sample % 64 == 0) units.load(State::random(random));
        const std::uint32_t r = random.next();
        if (sample % 8 == 0) {
            constexpr std::array<std::uint32_t, 4> moves{0, 2, 4, 6};
            const std::uint32_t word = 0x12U << 26 | moves[r & 3] << 21 | ((r >> 4) & 0xFFF) << 7;
            std::uint32_t x = random.next(), y = x;
            units.reference.execute(word, x), units.simd.execute(word, y);
            REQUIRE(x == y);
        } else {
            const std::uint32_t word = ((r & 1) ? 0x32U : 0x3AU) << 26 | ((r >> 4) & 31) << 16 | ((r >> 9) & 15) << 11 | ((r >> 13) & 15) << 7 | ((r >> 17) & 127);
            // Often near the end of DMEM, and aligned.
            const std::uint32_t base = (random.next() >> 6) & ((r >> 25) & 1 ? ~15U : ~0U) & ((r >> 26) & 1 ? ~0U : 0xFFFU);
            CAPTURE(word);
            CAPTURE(base);
            units.reference.access_memory(word, base, a), units.simd.access_memory(word, base, b);
            REQUIRE(a == b);
        }
        REQUIRE(save(units.reference) == save(units.simd));
    }
}
#endif
