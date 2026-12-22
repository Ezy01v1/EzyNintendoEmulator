#include <doctest/doctest.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "gc/gekko/gekko.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/vertex_loader.hpp"
#include "gc/gx_vertex.hpp"

using namespace ezy::gc;
using gx::LoadedVertex;
using gx::State;

namespace {
constexpr std::uint32_t kNone = 0, kDirect = 1, kIndex8 = 2, kIndex16 = 3;
constexpr std::uint32_t kU8 = 0, kS8 = 1, kU16 = 2, kS16 = 3, kF32 = 4;
constexpr std::size_t kMem1 = 0x01800000;

// VCD_LO / VCD_HI fields (Dolphin's TVtxDesc).
constexpr std::uint32_t pos(std::uint32_t t) { return t << 9; }
constexpr std::uint32_t nrm(std::uint32_t t) { return t << 11; }
constexpr std::uint32_t col(unsigned i, std::uint32_t t) { return t << (13 + 2 * i); }
constexpr std::uint32_t tex(unsigned n, std::uint32_t t) { return t << (2 * n); }
// VAT_A fields (UVAT_group0).
constexpr std::uint32_t pos_fmt(bool xyz, std::uint32_t f, std::uint32_t frac) { return (xyz ? 1u : 0u) | f << 1 | frac << 4; }
constexpr std::uint32_t nrm_fmt(bool nbt, std::uint32_t f, bool index3 = false) {
    return (nbt ? 1u << 9 : 0u) | f << 10 | (index3 ? 1u << 31 : 0u);
}
constexpr std::uint32_t col_fmt(unsigned i, std::uint32_t f) { return f << (14 + 4 * i); }

// A VAT group's three words.
struct Vat {
    std::uint32_t a = 0, b = 0, c = 0;
    // Texture coordinate n: elements bit, format and fraction (UVAT_group0-2).
    Vat& tex(unsigned n, bool st, std::uint32_t f, std::uint32_t frac) {
        const std::uint32_t e = st ? 1u : 0u;
        switch (n) {
            case 0: a |= e << 21 | f << 22 | frac << 25; break;
            case 1: b |= e << 0 | f << 1 | frac << 4; break;
            case 2: b |= e << 9 | f << 10 | frac << 13; break;
            case 3: b |= e << 18 | f << 19 | frac << 22; break;
            case 4: b |= e << 27 | f << 28; c |= frac; break;
            case 5: c |= e << 5 | f << 6 | frac << 9; break;
            case 6: c |= e << 14 | f << 15 | frac << 18; break;
            default: c |= e << 23 | f << 24 | frac << 27; break;
        }
        return *this;
    }
};

struct Bytes {
    std::vector<std::uint8_t> b;
    Bytes& u8(std::uint32_t v) {
        b.push_back(static_cast<std::uint8_t>(v));
        return *this;
    }
    Bytes& u16(std::uint32_t v) { return u8(v >> 8).u8(v); }
    Bytes& u32(std::uint32_t v) { return u16(v >> 16).u16(v); }
    Bytes& f32(float v) { return u32(std::bit_cast<std::uint32_t>(v)); }
};

void set_format(State& s, std::uint32_t lo, std::uint32_t hi, const Vat& v, unsigned vat = 0) {
    s.load_cp(0x50, lo);
    s.load_cp(0x60, hi);
    s.load_cp(static_cast<std::uint8_t>(0x70 | vat), v.a);
    s.load_cp(static_cast<std::uint8_t>(0x80 | vat), v.b);
    s.load_cp(static_cast<std::uint8_t>(0x90 | vat), v.c);
}

LoadedVertex one(const State& s, const Bytes& data, std::span<const std::uint8_t> mem1 = {}) {
    const auto v = gx::load_vertices(s, 0, data.b, 1, mem1);
    REQUIRE(v.size() == 1);
    return v[0];
}

void put(std::vector<std::uint8_t>& ram, std::uint32_t at, const Bytes& data) {
    std::copy(data.b.begin(), data.b.end(), ram.begin() + at);
}
}  // namespace

TEST_CASE("each position, normal, color and texcoord format decodes with its fraction shift") {
    State s;

    SUBCASE("positions: xy/xyz x u8/s8/u16/s16/f32, scaled by 1 / 2^PosFrac except floats") {
        set_format(s, pos(kDirect), 0, {pos_fmt(true, kU8, 2)});
        auto v = one(s, Bytes{}.u8(200).u8(4).u8(8));
        CHECK(v.pos[0] == 50.0f);
        CHECK(v.pos[1] == 1.0f);
        CHECK(v.pos[2] == 2.0f);

        set_format(s, pos(kDirect), 0, {pos_fmt(true, kS8, 1)});
        v = one(s, Bytes{}.u8(0xFE).u8(0x7F).u8(0x80));
        CHECK(v.pos[0] == -1.0f);
        CHECK(v.pos[1] == 63.5f);
        CHECK(v.pos[2] == -64.0f);

        set_format(s, pos(kDirect), 0, {pos_fmt(false, kU16, 8)});  // xy: z is 0
        v = one(s, Bytes{}.u16(0x8000).u16(0x0180));
        CHECK(v.pos[0] == 128.0f);
        CHECK(v.pos[1] == 1.5f);
        CHECK(v.pos[2] == 0.0f);

        set_format(s, pos(kDirect), 0, {pos_fmt(true, kS16, 4)});
        v = one(s, Bytes{}.u16(0xFFF0).u16(0x0010).u16(0x7FFF));
        CHECK(v.pos[0] == -1.0f);
        CHECK(v.pos[1] == 1.0f);
        CHECK(v.pos[2] == 2047.9375f);

        set_format(s, pos(kDirect), 0, {pos_fmt(true, kF32, 5)});  // the fraction does not apply
        v = one(s, Bytes{}.f32(1.5f).f32(-2.25f).f32(1e6f));
        CHECK(v.pos[0] == 1.5f);
        CHECK(v.pos[1] == -2.25f);
        CHECK(v.pos[2] == 1e6f);

        set_format(s, pos(kDirect), 0, {pos_fmt(false, 5, 3)});  // InvalidFloat5 reads as a float
        v = one(s, Bytes{}.f32(0.5f).f32(7.0f));
        CHECK(v.pos[0] == 0.5f);
        CHECK(v.pos[1] == 7.0f);
    }

    SUBCASE("normals: N and NBT, s8 / 2^6, s16 / 2^14, u8 / 2^7, u16 / 2^15, f32") {
        set_format(s, pos(kDirect) | nrm(kDirect), 0, {pos_fmt(false, kU8, 0) | nrm_fmt(false, kS8)});
        auto v = one(s, Bytes{}.u8(0).u8(0).u8(64).u8(0xC0).u8(32));
        CHECK(v.has_normal);
        CHECK(v.normal[0] == 1.0f);
        CHECK(v.normal[1] == -1.0f);
        CHECK(v.normal[2] == 0.5f);

        set_format(s, pos(kDirect) | nrm(kDirect), 0, {pos_fmt(false, kU8, 0) | nrm_fmt(false, kS16)});
        v = one(s, Bytes{}.u8(0).u8(0).u16(0x4000).u16(0xC000).u16(0x2000));
        CHECK(v.normal[0] == 1.0f);
        CHECK(v.normal[1] == -1.0f);
        CHECK(v.normal[2] == 0.5f);

        set_format(s, pos(kDirect) | nrm(kDirect), 0, {pos_fmt(false, kU8, 0) | nrm_fmt(false, kU8)});
        v = one(s, Bytes{}.u8(0).u8(0).u8(128).u8(64).u8(0));
        CHECK(v.normal[0] == 1.0f);
        CHECK(v.normal[1] == 0.5f);
        CHECK(v.normal[2] == 0.0f);

        set_format(s, pos(kDirect) | nrm(kDirect), 0, {pos_fmt(false, kU8, 0) | nrm_fmt(false, kU16)});
        v = one(s, Bytes{}.u8(0).u8(0).u16(0x8000).u16(0x4000).u16(0));
        CHECK(v.normal[0] == 1.0f);
        CHECK(v.normal[1] == 0.5f);

        set_format(s, pos(kDirect) | nrm(kDirect), 0, {pos_fmt(false, kU8, 0) | nrm_fmt(false, kF32)});
        v = one(s, Bytes{}.u8(0).u8(0).f32(0.25f).f32(-0.75f).f32(3.0f));
        CHECK(v.normal[0] == 0.25f);
        CHECK(v.normal[1] == -0.75f);
        CHECK(v.normal[2] == 3.0f);

        // NBT: normal, then tangent, then binormal (Dolphin's order: normals[1] is the tangent).
        set_format(s, pos(kDirect) | nrm(kDirect), 0, {pos_fmt(false, kU8, 0) | nrm_fmt(true, kS16)});
        Bytes d;
        d.u8(0).u8(0);
        for (int i = 1; i <= 9; ++i) d.u16(static_cast<std::uint32_t>(i) << 11);  // i / 8
        v = one(s, d);
        CHECK(v.normal[0] == 0.125f);
        CHECK(v.normal[2] == 0.375f);
        CHECK(v.tangent[0] == 0.5f);
        CHECK(v.tangent[2] == 0.75f);
        CHECK(v.binormal[0] == 0.875f);
        CHECK(v.binormal[2] == 1.125f);

        set_format(s, pos(kDirect), 0, {pos_fmt(false, kU8, 0)});
        CHECK_FALSE(one(s, Bytes{}.u8(0).u8(0)).has_normal);
    }

    SUBCASE("colors: RGB565, RGB8, RGBX8, RGBA4, RGBA6, RGBA8 to RGBA8 (R in the low byte)") {
        struct Case {
            std::uint32_t format;
            Bytes data;
            std::uint32_t rgba;
        };
        const Case cases[] = {
            {0, Bytes{}.u16(0x8410), 0xFF848284u},                // 565: 5/6 bits widened by replication
            {1, Bytes{}.u8(0x12).u8(0x34).u8(0x56), 0xFF563412u},  // RGB8, alpha 0xFF
            {2, Bytes{}.u8(0x12).u8(0x34).u8(0x56).u8(0x99), 0xFF563412u},  // RGBX8: the 4th byte is skipped
            {3, Bytes{}.u16(0x1234), 0x44332211u},                // RGBA4
            {4, Bytes{}.u8(0xFC).u8(0x08).u8(0x01), 0x048200FFu},  // RGBA6: 3F 00 20 01
            {5, Bytes{}.u8(0x12).u8(0x34).u8(0x56).u8(0x78), 0x78563412u},
        };
        for (const auto& c : cases) {
            CAPTURE(c.format);
            set_format(s, col(0, kDirect), 0, {col_fmt(0, c.format)});
            auto v = one(s, c.data);
            CHECK(v.color_count == 1);
            CHECK(v.color_mask == 1);
            CHECK(v.color[0] == c.rgba);
            // The same on color 1 alone: color 0 absent reads white (Dolphin's missing color).
            set_format(s, col(1, kDirect), 0, {col_fmt(1, c.format)});
            v = one(s, c.data);
            CHECK(v.color_count == 2);
            CHECK(v.color_mask == 2);
            CHECK(v.color[0] == 0xFFFFFFFFu);
            CHECK(v.color[1] == c.rgba);
        }
        set_format(s, col(0, kDirect), 0, {col_fmt(0, 6)});
        CHECK_THROWS_AS(gx::load_vertices(s, 0, {}, 0, {}), gx::GxError);
        set_format(s, col(1, kIndex8), 0, {col_fmt(1, 7)});
        CHECK_THROWS_AS(gx::load_vertices(s, 0, std::vector<std::uint8_t>{0}, 1, {}), gx::GxError);
    }

    SUBCASE("texture coordinates: s/st x the 5 types, scaled by 1 / 2^TexFrac except floats") {
        Vat vat;
        vat.tex(0, false, kU8, 1).tex(1, true, kS8, 0).tex(3, true, kU16, 8).tex(4, false, kS16, 15).tex(7, true, kF32, 9);
        set_format(s, 0, tex(0, kDirect) | tex(1, kDirect) | tex(3, kDirect) | tex(4, kDirect) | tex(7, kDirect), vat);
        const auto v = one(s, Bytes{}
                                  .u8(3)                    // tex0 s
                                  .u8(0xFF).u8(5)           // tex1 st
                                  .u16(0x0280).u16(0x0040)  // tex3 st
                                  .u16(0x4000)              // tex4 s
                                  .f32(0.25f).f32(-3.0f));  // tex7 st
        CHECK(v.tex_count == 8);
        CHECK(v.tex[0][0] == 1.5f);
        CHECK(v.tex[0][1] == 0.0f);
        CHECK(v.tex[1][0] == -1.0f);
        CHECK(v.tex[1][1] == 5.0f);
        CHECK(v.tex[2][0] == 0.0f);  // absent
        CHECK(v.tex[3][0] == 2.5f);
        CHECK(v.tex[3][1] == 0.25f);
        CHECK(v.tex[4][0] == 0.5f);
        CHECK(v.tex[7][0] == 0.25f);
        CHECK(v.tex[7][1] == -3.0f);
        // tex2, tex5 and tex6 from their own VAT words.
        Vat other;
        other.tex(2, true, kS16, 2).tex(5, false, kU8, 2).tex(6, true, kU16, 1);
        set_format(s, 0, tex(2, kDirect) | tex(5, kDirect) | tex(6, kDirect), other);
        const auto w = one(s, Bytes{}.u16(4).u16(0xFFFC).u8(6).u16(3).u16(1));
        CHECK(w.tex_count == 7);
        CHECK(w.tex[2][0] == 1.0f);
        CHECK(w.tex[2][1] == -1.0f);
        CHECK(w.tex[5][0] == 1.5f);
        CHECK(w.tex[6][0] == 1.5f);
        CHECK(w.tex[6][1] == 0.5f);
    }

    SUBCASE("matrix indices: one byte each (low 6 bits), else XF's MATRIXINDA/B") {
        // XF 0x1018: position 3, tex0 6, tex1 9, tex2 12, tex3 15; 0x1019: tex4 18 ... tex7 27.
        const std::uint32_t ind_a = 3u | 6u << 6 | 9u << 12 | 12u << 18 | 15u << 24;
        const std::uint32_t ind_b = 18u | 21u << 6 | 24u << 12 | 27u << 18;
        const std::uint32_t ab[2] = {ind_a, ind_b};
        s.load_xf(0x1018, ab);
        set_format(s, 0, 0, {});
        auto v = one(s, Bytes{});
        CHECK(v.pos_matrix == 3);
        CHECK(v.tex_matrix[0] == 6);
        CHECK(v.tex_matrix[3] == 15);
        CHECK(v.tex_matrix[4] == 18);
        CHECK(v.tex_matrix[7] == 27);
        CHECK(v.color_count == 0);
        CHECK(v.color_mask == 0);
        CHECK(v.tex_count == 0);

        set_format(s, 1u | 1u << 1 | 1u << 8, 0, {});  // PosMatIdx, Tex0MatIdx, Tex7MatIdx
        v = one(s, Bytes{}.u8(0x45).u8(0x07).u8(0x0A));
        CHECK(v.pos_matrix == 5);
        CHECK(v.tex_matrix[0] == 7);
        CHECK(v.tex_matrix[1] == 9);  // from XF
        CHECK(v.tex_matrix[7] == 10);
    }
}

TEST_CASE("indexed GX floats read unaligned XYZ and ST up to the last byte of MEM1") {
    std::vector<std::uint8_t> ram(21);
    State s(ram);
    s.load_cp(0xA0, 1);
    s.load_cp(0xA4, 13);
    put(ram, 1, Bytes{}.f32(-0.0f).f32(1.25f).f32(-3.0f).f32(0.75f).f32(-4.0f));
    for (auto format : {kF32, 5u, 6u, 7u}) {
        Vat vat{pos_fmt(true, format, 7)};
        vat.tex(0, true, format, 11);
        set_format(s, pos(kIndex16), tex(0, kIndex8), vat);
        const auto data = Bytes{}.u16(0).u8(0);
        const auto v = one(s, data, ram);
        CHECK(std::bit_cast<std::uint32_t>(v.pos[0]) == 0x80000000u);
        CHECK(v.pos[1] == 1.25f);
        CHECK(v.pos[2] == -3.0f);
        CHECK(v.tex[0][0] == 0.75f);
        CHECK(v.tex[0][1] == -4.0f);
        CHECK_THROWS_AS(gx::load_vertices(s, 0, data.b, 1, std::span(ram).first(12)), gx::GxError);
        try {
            gx::load_vertices(s, 0, data.b, 1, std::span(ram).first(20));
            FAIL("The ST pair extends one byte past MEM1");
        } catch (const gx::GxError& error) {
            CHECK(error.word_or_address == 13);
            CHECK(error.detail.find("texture coordinate") != std::string::npos);
        }
    }
}

TEST_CASE("indexed attributes read base + index × stride") {
    std::vector<std::uint8_t> ram(kMem1, 0);
    State s(ram);
    // Array bases are physical: the CP masks them with 0x03FFFFFF (CPMemory.cpp), so a cached
    // pointer reaches the same RAM. Strides keep their low 8 bits.
    s.load_cp(0xA0, 0x80001000);  // position
    s.load_cp(0xB0, 0x10C);       // stride 12
    CHECK(s.array_base(0) == 0x00001000);
    CHECK(s.array_stride(0) == 12);
    put(ram, 0x1000 + 2 * 12, Bytes{}.u16(0x0010).u16(0xFFF0).u16(0x0020));
    put(ram, 0x1000 + 0x102 * 12, Bytes{}.u16(0x0030).u16(0x0040).u16(0x0050));

    SUBCASE("8-bit index") {
        set_format(s, pos(kIndex8), 0, {pos_fmt(true, kS16, 4)});
        const auto v = one(s, Bytes{}.u8(2), ram);
        CHECK(v.pos[0] == 1.0f);
        CHECK(v.pos[1] == -1.0f);
        CHECK(v.pos[2] == 2.0f);
    }
    SUBCASE("16-bit index") {
        set_format(s, pos(kIndex16), 0, {pos_fmt(true, kS16, 4)});
        const auto v = one(s, Bytes{}.u16(0x0102), ram);
        CHECK(v.pos[0] == 3.0f);
        CHECK(v.pos[2] == 5.0f);
    }
    SUBCASE("normals, NBT with one index or three (NormalIndex3)") {
        s.load_cp(0xA1, 0x2000);
        s.load_cp(0xB1, 9);  // s8 NBT: 9 bytes an entry
        for (std::uint32_t e = 0; e < 4; ++e) {
            Bytes d;
            for (std::uint32_t k = 0; k < 9; ++k) d.u8(e * 9 + k);  // value / 64
            put(ram, 0x2000 + e * 9, d);
        }
        set_format(s, pos(kIndex8) | nrm(kIndex8), 0, {pos_fmt(true, kS16, 4) | nrm_fmt(true, kS8)});
        auto v = one(s, Bytes{}.u8(2).u8(1), ram);  // one index: entry 1's nine values
        CHECK(v.normal[0] == 9 / 64.0f);
        CHECK(v.tangent[0] == 12 / 64.0f);
        CHECK(v.binormal[2] == 17 / 64.0f);
        set_format(s, pos(kIndex8) | nrm(kIndex16), 0, {pos_fmt(true, kS16, 4) | nrm_fmt(true, kS8, true)});
        // Three 16-bit indices: N from entry 3, T from entry 0 (+3 values), B from entry 2 (+6).
        v = one(s, Bytes{}.u8(2).u16(3).u16(0).u16(2), ram);
        CHECK(v.normal[0] == 27 / 64.0f);
        CHECK(v.normal[2] == 29 / 64.0f);
        CHECK(v.tangent[0] == 3 / 64.0f);
        CHECK(v.binormal[0] == 24 / 64.0f);
        CHECK(v.binormal[2] == 26 / 64.0f);
    }
    SUBCASE("colors and texture coordinates use their own arrays") {
        s.load_cp(0xA3, 0x3000);  // color 1
        s.load_cp(0xB3, 4);
        put(ram, 0x3000 + 0x0105 * 4, Bytes{}.u8(0x11).u8(0x22).u8(0x33).u8(0x44));
        s.load_cp(0xA5, 0x4000);  // tex coord 1
        s.load_cp(0xB5, 6);
        put(ram, 0x4000 + 7 * 6, Bytes{}.u16(0x0028).u16(0xFFF8));
        Vat vat{pos_fmt(true, kS16, 4) | col_fmt(1, 5)};
        vat.tex(1, true, kS16, 4);
        set_format(s, pos(kIndex8) | col(1, kIndex16), tex(1, kIndex8), vat);
        const auto v = one(s, Bytes{}.u8(2).u16(0x0105).u8(7), ram);
        CHECK(v.color[1] == 0x44332211u);
        CHECK(v.tex[1][0] == 2.5f);
        CHECK(v.tex[1][1] == -0.5f);
    }
    SUBCASE("a position index of all ones skips the vertex (Dolphin's m_vertexSkip)") {
        set_format(s, pos(kIndex8), 0, {pos_fmt(true, kS16, 4)});
        const std::vector<std::uint8_t> data{0xFF, 2};
        const auto v = gx::load_vertices(s, 0, data, 2, ram);
        REQUIRE(v.size() == 1);
        CHECK(v[0].pos[0] == 1.0f);
    }
    SUBCASE("an index whose data falls outside MEM1 throws") {
        s.load_cp(0xA0, 0x017FFFF0);
        s.load_cp(0xB0, 0x40);
        set_format(s, pos(kIndex8), 0, {pos_fmt(true, kS16, 4)});
        CHECK_THROWS_AS(one(s, Bytes{}.u8(1), ram), gx::GxError);
        s.load_cp(0xB0, 0);
        set_format(s, pos(kIndex8), 0, {pos_fmt(true, kF32, 0)});  // 0x017FFFF0 + 12 bytes: inside
        CHECK_NOTHROW(one(s, Bytes{}.u8(9), ram));
        s.load_cp(0xA0, 0x017FFFF8);  // + 12 bytes: 4 past the end
        CHECK_THROWS_AS(one(s, Bytes{}.u8(0), ram), gx::GxError);
        // With no MEM1 at all, any indexed read throws.
        CHECK_THROWS_AS(one(s, Bytes{}.u8(0)), gx::GxError);
    }
}

TEST_CASE("the loader reads exactly the bytes gx_vertex sizes") {
    State s;
    std::uint32_t seed = 12345;
    auto next = [&seed] {
        seed = seed * 1664525u + 1013904223u;
        return seed;
    };
    int checked = 0;
    for (int i = 0; i < 4000; ++i) {
        const std::uint32_t lo = next() & 0x1FFFF, hi = next() & 0xFFFF;
        const Vat v{next(), next(), next()};
        set_format(s, lo, hi, v, 5);
        const auto expected = s.vertex_format().vertex_size(5);
        CAPTURE(lo);
        CAPTURE(hi);
        if (!expected) {
            CHECK_THROWS_AS(gx::loader_vertex_size(s, 5), gx::GxError);
            continue;
        }
        CHECK(gx::loader_vertex_size(s, 5) == *expected);
        ++checked;
    }
    CHECK(checked > 1000);
    // The data must be count vertices exactly.
    set_format(s, pos(kDirect), 0, {pos_fmt(true, kF32, 0)});
    CHECK_THROWS_AS(gx::load_vertices(s, 0, std::vector<std::uint8_t>(23), 2, {}), gx::GxError);
    CHECK(gx::load_vertices(s, 0, std::vector<std::uint8_t>(24), 2, {}).size() == 2);
    (void)kNone;
}

TEST_CASE("the loops for 16-bit indices match the general loader, which 8-bit indices use") {
    // Random bits everywhere: NaNs, denormals and both signs. The arrays end exactly at the end
    // of MEM1, so an entry past the last one must fail in both.
    std::uint32_t random = 12345;
    const auto next = [&] { return random = random * 1664525u + 1013904223u, random >> 16; };
    std::vector<std::uint8_t> ram(0x4000);
    for (auto& b : ram) b = static_cast<std::uint8_t>(next());
    const std::uint32_t strides[5] = {12, 12, 4, 0, 4};
    for (unsigned shape = 0; shape < 12; ++shape) {
        const unsigned normal = shape % 3;
        const bool color = (shape / 3 & 1) != 0, coord = shape / 6 != 0;
        for (const std::uint32_t matrices : {0u, 1u, 5u, 0x1FFu}) {
            const auto make = [&](std::uint32_t mode) {
                State s(ram);
                Vat v{pos_fmt(true, kF32, 9) | nrm_fmt(false, normal == 1 ? kS16 : kF32) | col_fmt(0, 5)};
                v.tex(0, true, kS16, 11);
                set_format(s, matrices | pos(mode) | nrm(normal ? mode : kNone) | col(0, color ? mode : kNone),
                           tex(0, coord ? mode : kNone), v);
                for (unsigned a = 0; a < 5; ++a) {
                    s.load_cp(static_cast<std::uint8_t>(0xA0 | a), static_cast<std::uint32_t>(ram.size()) - 254 * strides[a]);
                    s.load_cp(static_cast<std::uint8_t>(0xB0 | a), strides[a]);
                }
                return s;
            };
            const State narrow = make(kIndex8), wide = make(kIndex16);
            const unsigned attributes = 1u + (normal != 0) + color + coord;
            // Entries 0-253 exist; a position of all ones is skipped.
            const auto encode = [&](unsigned count, unsigned bad, Bytes& a, Bytes& b) {
                for (unsigned i = 0; i < count; ++i) {
                    for (unsigned m = 0; m < 9; ++m) {
                        if (!(matrices >> m & 1)) continue;
                        const auto value = next();
                        a.u8(value), b.u8(value);
                    }
                    for (unsigned n = 0; n < attributes; ++n) {
                        std::uint32_t index = next() % 254;
                        const bool skip = n == 0 && next() % 5 == 0;
                        if (i == count - 1 && n == bad) index = 254;
                        else if (skip) index = 0xFF;
                        a.u8(index), b.u16(index == 0xFF ? 0xFFFF : index);
                    }
                }
            };
            Bytes a, b;
            encode(40, 99, a, b);
            const auto expected = gx::load_vertices(narrow, 0, a.b, 40, ram);
            const auto actual = gx::load_vertices(wide, 0, b.b, 40, ram);
            CAPTURE(shape);
            CAPTURE(matrices);
            REQUIRE(actual.size() == expected.size());
            CHECK(actual.size() < 40);
            // Appending keeps what is there.
            auto twice = actual;
            gx::append_vertices(twice, wide, 0, b.b, 40, ram);
            REQUIRE(twice.size() == 2 * actual.size());
            for (std::size_t i = 0; i < expected.size(); ++i) {
                for (const LoadedVertex* v : std::initializer_list<const LoadedVertex*>{&actual[i], &twice[i], &twice[i + actual.size()]}) {
                    const auto& e = expected[i];
                    CHECK(std::memcmp(v->pos, e.pos, offsetof(LoadedVertex, pos_matrix)) == 0);  // every value's bits
                    CHECK(v->pos_matrix == e.pos_matrix);
                    CHECK(std::equal(v->tex_matrix, v->tex_matrix + 8, e.tex_matrix));
                    CHECK(v->has_normal == e.has_normal);
                    CHECK(v->color_count == e.color_count);
                    CHECK(v->tex_count == e.tex_count);
                    CHECK(v->color_mask == e.color_mask);
                }
            }
            for (unsigned bad = 0; bad < attributes; ++bad) {
                Bytes c, d;
                encode(1, bad, c, d);
                std::string general, fast;
                try { (void)gx::load_vertices(narrow, 0, c.b, 1, ram); } catch (const gx::GxError& e) { general = e.what(); }
                try { (void)gx::load_vertices(wide, 0, d.b, 1, ram); } catch (const gx::GxError& e) { fast = e.what(); }
                // Entry 254 of the attribute named is the first past the end, unless the vertex is skipped.
                CHECK(general == fast);
            }
        }
    }
}
