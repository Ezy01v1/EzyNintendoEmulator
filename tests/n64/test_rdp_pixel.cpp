// The prepared, four-channel versions of the texture filter and the combiner against the plain
// ones, over random modes, tiles and colors.
#include <doctest/doctest.h>

#include <cstdint>
#include <random>
#include <vector>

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

// One 32-bit pixel with antialiasing, image reads and depth on, blended as the games' opaque
// and cut-out surfaces: (pixel * alpha + memory * its coverage) / their sum.
class Edges : public ezy::n64::RdpRasterizer {
public:
    std::vector<std::uint8_t> ram = std::vector<std::uint8_t>(0x2000);
    static constexpr std::uint64_t kAntialias = 1U << 3, kDepth = 3U << 4, kReads = 1U << 6, kCoverageTimesAlpha = 1U << 12,
                                   kAlphaFromCoverage = 1U << 13, kMemoryWeights = 1U << 22 | 1U << 18, kNoDither = 3ULL << 38;

    explicit Edges(std::uint64_t modes) {
        solid_.modes = kAntialias | kDepth | kReads | kMemoryWeights | kNoDither | modes;
        pixel_size_ = 3, color_width_ = 16;
        mask_address_ = 0x1000;
        ram[0x1000] = 0xFF, ram[0x1001] = 0xFC;  // the farthest
    }
    // Whether the pixel passed.
    bool draw(unsigned grey, std::uint32_t z, unsigned coverage, unsigned alpha = 255) {
        bool same_surface = true;
        if (!depth_test(0, 0, z, 1, coverage, same_surface, ram)) return false;
        const Rgba color{grey, grey, grey, alpha};
        if (write_opaque_pixel(0, 0, color, Rgba{}, coverage, same_surface, ram)) write_depth(0, 0, z, 1, ram);
        return true;
    }
    [[nodiscard]] unsigned grey() const { return ram[0]; }
    [[nodiscard]] unsigned coverage() const { return (ram[3] >> 5) + 1; }
    void hold(unsigned grey_value, unsigned count) {
        ram[0] = ram[1] = ram[2] = static_cast<std::uint8_t>(grey_value);
        ram[3] = static_cast<std::uint8_t>((count - 1) << 5);
    }
};

}  // namespace

// Super Mario 64's trees and Spider-Man's walls let the background through at such pixels.
TEST_CASE("the two sides of an edge inside a surface leave nothing of what is behind") {
    for (const std::uint64_t cut_out : {std::uint64_t{0}, Edges::kCoverageTimesAlpha | Edges::kAlphaFromCoverage}) {
        for (unsigned first = 1; first < 8; ++first) {
            for (unsigned behind = 1; behind <= 8; ++behind) {
                CAPTURE(cut_out);
                CAPTURE(first);
                CAPTURE(behind);
                Edges edges(cut_out);
                REQUIRE(edges.draw(200, 0x3EC0C, 8));
                edges.hold(200, behind);  // itself perhaps the edge of something
                // Two triangles of one plane, clearly in front, that share the pixel.
                REQUIRE(edges.draw(40, 0x3360A, first));
                CHECK(edges.grey() == 40);
                CHECK(edges.coverage() == first);
                REQUIRE(edges.draw(40, 0x3360A, 8 - first));
                CHECK(edges.grey() == 40);
                CHECK(edges.coverage() == 8);
            }
        }
    }
}

TEST_CASE("an edge blends with the same surface, by coverage") {
    Edges edges(Edges::kAlphaFromCoverage | Edges::kCoverageTimesAlpha);
    REQUIRE(edges.draw(80, 0x3360A, 4));
    REQUIRE(edges.draw(160, 0x3360A, 3));
    // Weights: 3 of 8 as five bits (12) and the memory's stored coverage, 3 (12).
    CHECK(edges.grey() == 120);
    CHECK(edges.coverage() == 7);
}

TEST_CASE("the prepared RDP combiner gives the plain one's colors and noise") {
    Pixels pixels;
    for (unsigned i = 0; i < 40000; ++i) pixels.check_combiner();
}

TEST_CASE("the prepared RDP texture filter gives the plain one's texels") {
    Pixels pixels;
    for (unsigned i = 0; i < 40000; ++i) pixels.check_sampler();
}
