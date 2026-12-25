#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include "n64/rdp_hidden_bits.hpp"
#include <span>
#include "n64/rdp_worker.hpp"

namespace ezy::n64 {

// State and execution owned by the raster thread; serialize only after draining.
class RdpRasterizer {
protected:
    void execute_packet(const RdpPacket& packet, std::span<std::uint8_t> rdram);
    static constexpr std::uint64_t kTexturePerspective = 1ULL << 51;
    void execute(std::uint64_t word, std::span<std::uint8_t> rdram);
    [[nodiscard]] bool can_fill() const;
    void fill_rectangle(std::uint64_t word, std::span<std::uint8_t> rdram) const;
    void draw_flat_rectangle(std::uint64_t word, std::span<std::uint8_t> rdram) const;
    bool try_constant_rectangle(unsigned left, unsigned top, unsigned right, unsigned bottom,
                                const std::array<unsigned, 4>& color, std::span<std::uint8_t> rdram) const;
    void draw_triangle(std::span<std::uint8_t> rdram) const;
    void fill_span(unsigned y, unsigned left, unsigned right, std::span<std::uint8_t> rdram) const;
    [[nodiscard]] bool field_matches(unsigned y) const;
    [[nodiscard]] bool can_write_opaque() const;
    [[nodiscard]] std::uint32_t rectangle_depth() const;
    [[nodiscard]] unsigned rectangle_dz() const;
    [[nodiscard]] unsigned hidden_bits(std::size_t address) const;
    void set_hidden_bits(std::size_t address, unsigned bits) const;
    [[nodiscard]] unsigned memory_coverage(unsigned x, unsigned y, std::span<const std::uint8_t> rdram) const;
    // `same_surface`: not clearly in front of what the pixel holds, so an edge between the two
    // is inside a surface and the blender smooths it.
    [[nodiscard]] bool depth_test(unsigned x, unsigned y, std::uint32_t z, unsigned dz, unsigned& coverage,
                                  bool& same_surface, std::span<std::uint8_t> rdram) const;
    using Rgba = std::array<unsigned, 4>;
    [[nodiscard]] unsigned texels_read() const;
    unsigned next_noise() const;
    // Noise restarts from (primitive, row) so that every row gets the same values however
    // the rows are split between band workers (hardware noise is random anyway).
    void reseed_noise(std::uint32_t row) const {
        noise_state_ = (primitive_serial_ * 0x9E3779B1U) ^ (row * 0x85EBCA77U) ^ 0x27D4EB2FU;
    }
    struct LodLevel {
        unsigned first, second;  // TEXEL0 and TEXEL1 tile offsets from the primitive's tile
        int fraction;            // LOD_FRACTION combiner input (9-bit signed)
    };
    [[nodiscard]] LodLevel select_lod(int step, unsigned max_level) const;
    [[nodiscard]] Rgba combine(const Rgba& texel0, const Rgba& texel1, const Rgba& shade, int lod_fraction = 0,
                               const Rgba* next_texel0 = nullptr) const;
    // combine() with everything that stays the same over a primitive worked out before, so four
    // channels are done at once (rdp_pixel.cpp). Same result and same use of the noise.
    struct CombinerSetup {
        struct Cycle { std::array<std::uint8_t, 4> rgb{}, alpha{}; };  // rows of `table` for A, B, C and D
        alignas(16) std::array<std::array<std::int32_t, 4>, 23> table;
        Cycle first, last;
        bool two_cycles = false, simd = false;
        bool next_texel0 = false;  // it reads the next pixel's TEXEL0
    };
    [[nodiscard]] CombinerSetup combiner_setup() const;
    [[nodiscard]] Rgba combine(CombinerSetup& setup, const Rgba& texel0, const Rgba& texel1, const Rgba& shade,
                               int lod_fraction, const Rgba& next_texel0) const;
    void write_depth(unsigned x, unsigned y, std::uint32_t z, unsigned dz, std::span<std::uint8_t> rdram) const;
    bool write_opaque_pixel(unsigned x, unsigned y, const Rgba& combined, const Rgba& shade, unsigned coverage,
                            bool same_surface, std::span<std::uint8_t> rdram) const;
    void load_texture(std::uint64_t word, bool block, std::span<const std::uint8_t> rdram);
    void load_palette(std::uint64_t word, std::span<const std::uint8_t> rdram);
    void draw_textured_rectangle(std::span<std::uint8_t> rdram) const;
    void copy_rectangle(std::span<std::uint8_t> rdram) const;

    struct Tile {
        std::uint64_t descriptor = 0, bounds = 0;

        template <class Ar>
        void serialize(Ar& ar) { ar(descriptor), ar(bounds); }
    };

    [[nodiscard]] bool can_sample_texture(const Tile& tile, bool allow_lod = false) const;
    [[nodiscard]] Rgba sample_texel(const Tile& tile, int s, int t) const;
    [[nodiscard]] std::uint16_t read_texel(const Tile& tile, unsigned s, unsigned t, unsigned bank) const;
    [[nodiscard]] Rgba sample_texture_rgba(const Tile& tile, int s, int t) const;

    // The same for sample_texel(): the tile's fields and the modes that say how to read it.
    struct Sampler {
        struct Axis {
            unsigned shift = 0, mirror = 0, mask = 0;
            int origin = 0, high = 0, last = 0;
            bool clamp = false;
        };
        enum class Kind : std::uint8_t { I, Ia4, Ia8, Ia16, Rgba16, Rgba32 };
        const Tile* tile = nullptr;
        Axis s, t;
        unsigned size = 0, base = 0, row = 0, palette = 0;  // base and row in nibbles
        Kind kind = Kind::I;
        bool indexed = false, filter = false, average = false;
    };
    [[nodiscard]] Sampler sampler(const Tile& tile) const;
    [[nodiscard]] Rgba sample(const Sampler& sampler, int s, int t) const;

    struct TextureState {
        std::uint64_t image = 0;
        std::array<Tile, 8> tiles{};
        std::array<std::uint16_t, 2048> tmem{};  // 4 KiB, in physical halfword order

        template <class Ar>
        void serialize(Ar& ar) { ar(image), ar(tiles), ar(tmem); }
    };

    struct SolidState {
        std::uint64_t modes = 0, combine = 0;
        std::uint32_t blend = 0, fog = 0, primitive = 0, environment = 0;
        std::uint32_t format = 0;

        template <class Ar>
        void serialize(Ar& ar) {
            ar(modes), ar(combine), ar(blend), ar(fog), ar(primitive), ar(environment), ar(format);
        }
    };

    std::uint32_t color_address_ = 0, color_width_ = 0, pixel_size_ = 0;
    std::uint32_t fill_color_ = 0, cycle_type_ = 0;
    // Two 10.2 fixed-point coordinate pairs and the field selection bits.
    std::uint64_t scissor_ = 0;
    std::array<std::uint64_t, 22> raster_command_{};  // up to edges, shade, texture and depth
    std::uint32_t mask_address_ = 0, prim_depth_ = 0;  // Set Mask Image and Set Prim Depth
    std::uint64_t key_gb_ = 0;  // Set Key GB
    std::uint32_t key_r_ = 0;   // Set Key R
    std::uint64_t convert_ = 0;   // Set Convert: K0..K5, 9 bits each
    std::uint32_t prim_lod_ = 0;  // Set Primitive Color: min level and LOD fraction
    mutable std::uint32_t noise_state_ = 1;
    std::uint32_t primitive_serial_ = 1;  // draws so far: the noise seed, saved in states
    // RDRAM hidden bits: depth writes keep the DZ code's low bits, 16-bit color writes the
    // coverage's low bits, and fills and COPY each halfword's low bit. Band copies share the table.
    std::shared_ptr<RdpHiddenBits> hidden_ = std::make_shared<RdpHiddenBits>();
    // Threaded rendering splits rows between band workers in groups of 4: this copy draws
    // the groups with (y / 4) % band_count_ == band_index_. Not saved: set by the owner.
    unsigned band_index_ = 0, band_count_ = 1;
    SolidState solid_;
    TextureState texture_;
};

} // namespace ezy::n64
