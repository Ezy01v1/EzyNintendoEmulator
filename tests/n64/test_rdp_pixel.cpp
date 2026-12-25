// The prepared, four-channel versions of the texture filter and the combiner against the plain
// ones, over random modes, tiles and colors.
#include <doctest/doctest.h>

#include <cstdint>
#include <random>

#include "n64/rdp_rasterizer.hpp"

namespace {

class Pixels : public ezy::n64::RdpRasterizer {
public:
    std::mt19937_64 random{20261224};

    unsigned below(unsigned n) { return static_cast<unsigned>(random() % n); }
    Rgba color() { return {below(256), below(256), below(256), below(256)}; }

    void check_combiner() {
        solid_.combine = random();
        solid_.modes = random() & ~(below(8) ? 1ULL << 40 : 0);  // now and then the chroma key
        solid_.primitive = static_cast<std::uint32_t>(random());
        solid_.environment = static_cast<std::uint32_t>(random());
        key_gb_ = random(), convert_ = random() & 0x3FFFFFFFFFFFFFULL;
        key_r_ = static_cast<std::uint32_t>(random()), prim_lod_ = static_cast<std::uint32_t>(random());
        cycle_type_ = below(2);
        CombinerSetup setup = combiner_setup();
        for (unsigned pixel = 0; pixel < 4; ++pixel) {
            const Rgba texel0 = color(), texel1 = color(), shade = color(), next = color();
            const int fraction = static_cast<int>(below(512)) - 256;
            const auto seed = noise_state_;
            const Rgba expected = combine(texel0, texel1, shade, fraction, &next);
            const auto after = noise_state_;
            noise_state_ = seed;
            // Without next_texel0 the caller does not even read it.
            const Rgba got = combine(setup, texel0, texel1, shade, fraction, setup.next_texel0 ? next : color());
            CAPTURE(solid_.combine);
            CAPTURE(solid_.modes);
            CAPTURE(cycle_type_);
            REQUIRE(got == expected);
            REQUIRE(noise_state_ == after);
        }
    }

    void check_sampler() {
        for (unsigned i = 0; i < 64; ++i) texture_.tmem[below(2048)] = static_cast<std::uint16_t>(random());
        solid_.modes = random();
        Tile tile{random(), random()};
        if (below(2)) tile.descriptor &= ~((15ULL << 10) | 15ULL);  // usually no shift
        const Sampler prepared = sampler(tile);
        for (unsigned i = 0; i < 16; ++i) {
            const int range = below(2) ? 65536 : 2048;
            int s = static_cast<int>(below(static_cast<unsigned>(range))) - range / 2;
            int t = static_cast<int>(below(static_cast<unsigned>(range))) - range / 2;
            if (below(4) == 0) s = (s & ~31) | 16, t = (t & ~31) | 16;  // the middle of four texels
            CAPTURE(tile.descriptor);
            CAPTURE(tile.bounds);
            CAPTURE(solid_.modes);
            CAPTURE(s);
            CAPTURE(t);
            REQUIRE(sample(prepared, s, t) == sample_texel(tile, s, t));
        }
    }
};

}  // namespace

TEST_CASE("the prepared RDP combiner gives the plain one's colors and noise") {
    Pixels pixels;
    for (unsigned i = 0; i < 40000; ++i) pixels.check_combiner();
}

TEST_CASE("the prepared RDP texture filter gives the plain one's texels") {
    Pixels pixels;
    for (unsigned i = 0; i < 40000; ++i) pixels.check_sampler();
}
