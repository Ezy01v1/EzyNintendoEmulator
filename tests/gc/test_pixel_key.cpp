// The pixel shader key, its constants and the host blend state from the GX registers (Dolphin's
// GetPixelShaderUid, PixelShaderManager and BlendingState::Generate).
#include <doctest/doctest.h>

#include <bit>
#include <cstdint>

#include "gc/gx/draw_state.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/pixel_key.hpp"

using namespace ezy::gc;

namespace {
void bp(gx::State& s, std::uint8_t reg, std::uint32_t value) { s.load_bp(std::uint32_t{reg} << 24 | value); }

// Colour combiner with the four inputs (a, b, c, d) and nothing else set.
constexpr std::uint32_t cc(unsigned a, unsigned b, unsigned c, unsigned d) { return a << 12 | b << 8 | c << 4 | d; }
// Alpha combiner with the four inputs and the swap selections.
constexpr std::uint32_t ac(unsigned a, unsigned b, unsigned c, unsigned d, unsigned rswap = 0, unsigned tswap = 0) {
    return a << 13 | b << 10 | c << 7 | d << 4 | tswap << 2 | rswap;
}
constexpr unsigned kCRasColor = 10, kCTexColor = 8, kCKonst = 14, kCZero = 15;
constexpr unsigned kARasAlpha = 5, kATexAlpha = 4, kAKonst = 6, kAZero = 7;

// The EFB-sized viewport the draw_state tests need (draw_state checks it).
gx::State with_viewport() {
    gx::State s;
    const float vp[6] = {320, -264, 16777215, 662, 606, 16777215};
    std::uint32_t w[6];
    for (int i = 0; i < 6; ++i) w[i] = std::bit_cast<std::uint32_t>(vp[i]);
    s.load_xf(0x101A, w);
    return s;
}
}  // namespace

TEST_CASE("TEV colour and konst registers latch by the type bit") {
    gx::State s;
    bp(s, 0xE2, 0x123u << 12 | 0x045u);              // c0: red 0x45, alpha 0x123
    bp(s, 0xE3, 0x7FFu << 12 | 0x400u);              // c0: blue -1024, green -1
    bp(s, 0xE6, 1u << 23 | 0x0FFu << 12 | 0x080u);   // K3: red 0x80, alpha 0xFF
    bp(s, 0xE7, 1u << 23 | 0x010u << 12 | 0x020u);   // K3: blue 0x20, green 0x10
    CHECK(s.tev_colors()[1] == std::array<std::int32_t, 4>{0x45, -1, -1024, 0x123});
    CHECK(s.tev_konst()[3] == std::array<std::int32_t, 4>{0x80, 0x10, 0x20, 0xFF});
    CHECK(s.tev_colors()[3] == std::array<std::int32_t, 4>{0, 0, 0, 0});  // konst write left c2 alone
    const auto k = gx::pixel_constants(s);
    CHECK(k.colors[1] == s.tev_colors()[1]);
    CHECK(k.konst[3] == s.tev_konst()[3]);
}

TEST_CASE("the key keeps only what the shader reads") {
    gx::State a;
    bp(a, 0x00, 1u | 1u << 10);  // one texgen, two stages
    bp(a, 0xC0, cc(kCZero, kCZero, kCZero, kCRasColor));
    bp(a, 0xC1, ac(kAZero, kAZero, kAZero, kARasAlpha));
    bp(a, 0xC2, cc(kCTexColor, kCZero, kCZero, kCZero));
    bp(a, 0xC3, ac(kAZero, kAZero, kAZero, kAZero));
    bp(a, 0x28, 1u << 7 | 0x0FFFu << 12);  // stage 0: colour 1, no texture; stage 1: map 7, coord 7, enabled, zero
    const auto key = gx::make_pixel_key(a);
    CHECK(key.stages == 2);
    CHECK(key.texgens == 1);
    CHECK(key.stage[0].ras == 1);
    CHECK_FALSE(key.stage[0].texture);
    CHECK(key.stage[1].texture);
    CHECK(key.stage[1].texmap == 7);
    CHECK(key.stage[1].texcoord == 0);  // coordinate 7 >= one texgen: coordinate 0
    CHECK(key.stage[1].ras == 0);       // no raster input in stage 1: default
    CHECK(key.stage[2] == gx::TevStageKey{});

    SUBCASE("a konst selection matters only with a konst input") {
        gx::State b = a;
        bp(b, 0xF6, 5u << 4 | 9u << 9);
        CHECK(gx::make_pixel_key(b) == key);
        bp(b, 0xC0, cc(kCKonst, kCZero, kCZero, kCRasColor));
        CHECK(gx::make_pixel_key(b).stage[0].konst_color == 5);
        CHECK(gx::make_pixel_key(b).stage[0].konst_alpha == 9);
    }
    SUBCASE("swap tables come from KSEL pairs") {
        gx::State b = a;
        // Table 1: KSEL 2 (r, g) and 3 (b, a): r <- a, g <- b, b <- g, a <- r.
        bp(b, 0xF8, 3u | 2u << 2);
        bp(b, 0xF9, 1u | 0u << 2);
        CHECK(gx::make_pixel_key(b) == key);            // stage 0 still uses table 0
        bp(b, 0xC1, ac(kAZero, kAZero, kAZero, kARasAlpha, 1, 1));  // ras table 1; tex table unused
        const auto swapped = gx::make_pixel_key(b);
        CHECK(swapped.stage[0].ras_swap == std::array<std::uint8_t, 4>{3, 2, 1, 0});
        CHECK(swapped.stage[0].tex_swap == std::array<std::uint8_t, 4>{0, 1, 2, 3});
        bp(b, 0xC3, ac(kAZero, kAZero, kAZero, kATexAlpha, 0, 1));
        CHECK(gx::make_pixel_key(b).stage[1].tex_swap == std::array<std::uint8_t, 4>{3, 2, 1, 0});
    }
    SUBCASE("no texgens: nothing samples") {
        gx::State b = a;
        bp(b, 0x00, 1u << 10);
        CHECK_FALSE(gx::make_pixel_key(b).stage[1].texture);
    }
    CHECK(std::hash<gx::PixelShaderKey>{}(key) == std::hash<gx::PixelShaderKey>{}(gx::make_pixel_key(a)));
    CHECK(std::hash<gx::PixelShaderKey>{}(key) != std::hash<gx::PixelShaderKey>{}(gx::PixelShaderKey{}));
}

TEST_CASE("alpha test outcome as Dolphin's TestResult") {
    using R = gx::AlphaTestResult;
    const auto reg = [](unsigned comp0, unsigned comp1, unsigned logic) { return comp0 << 16 | comp1 << 19 | logic << 22; };
    constexpr unsigned kNever = 0, kGreater = 4, kAlways = 7;
    CHECK(gx::alpha_test_result(reg(kAlways, kAlways, 0)) == R::Pass);
    CHECK(gx::alpha_test_result(reg(kNever, kGreater, 0)) == R::Fail);
    CHECK(gx::alpha_test_result(reg(kGreater, kAlways, 0)) == R::Undetermined);
    CHECK(gx::alpha_test_result(reg(kGreater, kAlways, 1)) == R::Pass);
    CHECK(gx::alpha_test_result(reg(kNever, kNever, 1)) == R::Fail);
    CHECK(gx::alpha_test_result(reg(kAlways, kNever, 2)) == R::Pass);
    CHECK(gx::alpha_test_result(reg(kAlways, kAlways, 2)) == R::Fail);
    CHECK(gx::alpha_test_result(reg(kAlways, kNever, 3)) == R::Fail);
    CHECK(gx::alpha_test_result(reg(kNever, kNever, 3)) == R::Pass);

    gx::State s;
    CHECK_FALSE(gx::make_pixel_key(s).alpha_test);  // reset: Never AND Never, no depth test: masked, not tested
    bp(s, 0xF3, reg(kAlways, kAlways, 0));
    CHECK_FALSE(gx::make_pixel_key(s).alpha_test);
    bp(s, 0xF3, reg(kGreater, kAlways, 0) | 0x40);
    auto key = gx::make_pixel_key(s);
    CHECK(key.alpha_test);
    CHECK(key.alpha_comp0 == kGreater);
    CHECK(gx::pixel_constants(s).alpha[0] == 0x40);
    CHECK_FALSE(key.early_z);
    bp(s, 0x40, 1);           // depth test on
    bp(s, 0x43, 0x40);        // early Z
    CHECK(gx::make_pixel_key(s).early_z);
    bp(s, 0xF3, reg(kNever, kNever, 0));  // always fails, early Z: depth only, no test
    CHECK_FALSE(gx::make_pixel_key(s).alpha_test);
    bp(s, 0x43, 0);
    CHECK(gx::make_pixel_key(s).alpha_test);  // always fails, late Z: discard
}

TEST_CASE("the default key reads as the reset registers") {
    gx::State s;
    bp(s, 0xF3, 7u << 16 | 7u << 19);  // alpha test always passes
    bp(s, 0xC0, 0x08FFFA);
    bp(s, 0xC1, 0x08FFD0);
    bp(s, 0xF6, 0u | 1u << 2);  // swap table 0 the identity, as the SDK sets it
    bp(s, 0xF7, 2u | 3u << 2);
    CHECK(gx::make_pixel_key(s) == gx::PixelShaderKey{});
}

TEST_CASE("pixel formats, dither, dst alpha and fog in the key and constants") {
    gx::State s;
    bp(s, 0x43, 1);  // RGBA6_Z24
    bp(s, 0x41, 1u << 2 | 1u << 4);  // dither, alpha update
    bp(s, 0x42, 1u << 8 | 0x5A);
    auto key = gx::make_pixel_key(s);
    CHECK(key.rgba6);
    CHECK(key.dither);
    CHECK(key.dst_alpha);
    CHECK(gx::pixel_constants(s).alpha[3] == 0x5A);
    bp(s, 0x43, 2);  // RGB565_Z16 draws as RGB8
    key = gx::make_pixel_key(s);
    CHECK_FALSE(key.rgba6);
    CHECK_FALSE(key.dither);
    CHECK_FALSE(key.dst_alpha);

    // Fog: A = 1.5 (exp 127, mantissa 0x400), C = -0.25, B = 0x123456 >> 3, linear, orthographic.
    bp(s, 0xEE, 127u << 11 | 0x400u);
    bp(s, 0xEF, 0x123456);
    bp(s, 0xF0, 3);
    bp(s, 0xF1, 1u << 19 | 125u << 11 | 2u << 21 | 1u << 20);
    bp(s, 0xF2, 0x102030);
    key = gx::make_pixel_key(s);
    CHECK(key.fog == 2);
    CHECK(key.fog_orthographic);
    const auto k = gx::pixel_constants(s);
    CHECK(k.fog_float[0] == 1.5f);
    CHECK(k.fog_float[1] == -0.25f);
    CHECK(k.fog_int[1] == 0x123456);
    CHECK(k.fog_int[3] == 3);
    CHECK(k.fog_color == std::array<std::int32_t, 4>{0x10, 0x20, 0x30, 0});
}

TEST_CASE("texture sizes and coordinate scales in the constants") {
    gx::State s;
    bp(s, 0xA9, 63u | 31u << 10);  // texture map 5: 64 x 32
    bp(s, 0x34, 127);              // coordinate 2: s scale 128
    bp(s, 0x35, 15);               //               t scale 16
    const auto k = gx::pixel_constants(s);
    CHECK(k.texdims[5][0] == 64);
    CHECK(k.texdims[5][1] == 32);
    CHECK(k.texdims[2][2] == 128);
    CHECK(k.texdims[2][3] == 16);
}

TEST_CASE("fog range adjustment is in the key and its table in the constants") {
    gx::State s;
    bp(s, 0xF1, 2u << 21);
    CHECK_FALSE(gx::make_pixel_key(s).fog_range);
    const std::size_t hash = gx::make_pixel_key(s).hash();
    bp(s, 0xE8, 1u << 10 | (320u + 342u));
    for (unsigned i = 0; i < 5; ++i) bp(s, static_cast<std::uint8_t>(0xE9 + i), (0x102u + 2 * i) << 12 | (0x101u + 2 * i));
    CHECK(gx::make_pixel_key(s).fog_range);
    CHECK(gx::make_pixel_key(s).hash() != hash);
    const auto k = gx::pixel_constants(s);
    CHECK(k.fog_range[0] == 1.0f);
    CHECK(k.fog_range[1] == 257.0f / 256.0f);
    CHECK(k.fog_range[2] == 258.0f / 256.0f);
    CHECK(k.fog_range[10] == 266.0f / 256.0f);
    CHECK(k.fog_range[11] == 320.0f);
}

TEST_CASE("unsupported pixel features stop with an error") {
    gx::State s;
    SUBCASE("z freeze") {
        bp(s, 0x00, 1u << 19);
        CHECK_THROWS_AS((void)gx::make_pixel_key(s), gx::GxError);
    }
    SUBCASE("a Z24 colour format") {
        bp(s, 0x43, 3);
        CHECK_THROWS_AS((void)gx::make_pixel_key(s), gx::GxError);
    }
}

// Indirect texturing (Dolphin's GetPixelShaderUid and PixelShaderManager, read 2026-12-02).
TEST_CASE("the key records indirect commands and the indirect stages in use") {
    gx::State s;
    bp(s, 0x00, 2u | 2u << 16);  // 2 texgens, 2 indirect stages, 1 TEV stage
    bp(s, 0x10, 1u | 1u << 9);   // bt 1, matrix 0
    SUBCASE("map and coordinate from IREF") {
        bp(s, 0x27, 3u << 6 | 1u << 9 | 5u | 7u << 3);
        const auto key = gx::make_pixel_key(s);
        CHECK(key.stage[0].indirect == (1u | 1u << 9));
        CHECK(key.ind_stages == 2);
        CHECK_FALSE(key.indirect[0].used);
        CHECK(key.indirect[1] == gx::IndirectStageKey{true, 3, 1});
    }
    SUBCASE("a coordinate not below numtexgens reads coordinate 0") {
        bp(s, 0x27, 3u << 6 | 7u << 9);
        CHECK(gx::make_pixel_key(s).indirect[1] == gx::IndirectStageKey{true, 3, 0});
    }
}

TEST_CASE("indirect state of unused stages is ignored") {
    gx::State s;
    bp(s, 0x11, 0x1FFFFF);
    gx::PixelShaderKey key;
    CHECK_NOTHROW(key = gx::make_pixel_key(s));
    CHECK(key == gx::make_pixel_key(gx::State{}));
}

TEST_CASE("indirect matrices and scales stay out of the key") {
    gx::State s;
    bp(s, 0x00, 1u | 1u << 16);
    bp(s, 0x10, 1u << 9);
    const auto key = gx::make_pixel_key(s);
    const auto constants = gx::pixel_constants(s);
    for (std::uint8_t reg = 0x06; reg <= 0x0E; ++reg) bp(s, reg, 0x123456u + reg);
    bp(s, 0x25, 0x4321);
    bp(s, 0x26, 0x8765);
    CHECK(gx::make_pixel_key(s) == key);
    CHECK(gx::make_pixel_key(s).hash() == key.hash());
    CHECK_FALSE(gx::pixel_constants(s) == constants);
}

TEST_CASE("indirect matrices decode as PixelShaderManager") {
    gx::State s;
    bp(s, 0x09, 0x7FFu | 0x001u << 11 | 3u << 22);
    bp(s, 0x0A, 0x400u | 0x3FFu << 11 | 2u << 22);
    bp(s, 0x0B, 5u | 0x7FBu << 11 | 3u << 22);  // bit 23 set: the hardware ignores it
    const auto k = gx::pixel_constants(s);
    // scale = 3 | 2 << 2 | 1 << 4 = 27
    CHECK(k.ind_matrix[2] == std::array<std::int32_t, 4>{-1, -1024, 5, 17 - 27});
    CHECK(k.ind_matrix[3] == std::array<std::int32_t, 4>{1, 1023, -5, 17 - 27});
    CHECK(k.ind_matrix[0] == std::array<std::int32_t, 4>{0, 0, 0, 17});
}

TEST_CASE("indirect coordinate scales come from RAS1_SS0/1") {
    gx::State s;
    bp(s, 0x25, 1u | 2u << 4 | 3u << 8 | 4u << 12);
    bp(s, 0x26, 5u | 6u << 4 | 7u << 8 | 8u << 12);
    const auto k = gx::pixel_constants(s);
    CHECK(k.ind_scale[0] == std::array<std::int32_t, 4>{1, 2, 3, 4});
    CHECK(k.ind_scale[1] == std::array<std::int32_t, 4>{5, 6, 7, 8});
}

TEST_CASE("invalid indirect commands stop with an error") {
    gx::State s;
    SUBCASE("a matrix id without a matrix") {
        bp(s, 0x10, 1u << 11);
        CHECK_THROWS_AS((void)gx::make_pixel_key(s), gx::GxError);
        try {
            (void)gx::make_pixel_key(s);
        } catch (const gx::GxError& e) {
            CHECK(e.word_or_address == 0x10);
        }
    }
    SUBCASE("matrix id 3 on an existing indirect stage") {
        bp(s, 0x00, 1u << 16);
        bp(s, 0x10, 1u << 9 | 3u << 11);
        CHECK_THROWS_AS((void)gx::make_pixel_key(s), gx::GxError);
    }
    SUBCASE("a dynamic matrix needs the stage's texture coordinate") {
        bp(s, 0x00, 1u | 1u << 16);           // one texgen, one indirect stage
        bp(s, 0x10, 1u << 9 | 1u << 11);      // matrix 0, dynamic S
        bp(s, 0x28, 1u << 3);                 // TEV stage 0 coordinate 1: not below numtexgens
        CHECK_THROWS_AS((void)gx::make_pixel_key(s), gx::GxError);
        bp(s, 0x10, 1u << 9 | 2u << 11);      // dynamic T
        CHECK_THROWS_AS((void)gx::make_pixel_key(s), gx::GxError);
        bp(s, 0x28, 0);                       // coordinate 0
        CHECK_NOTHROW((void)gx::make_pixel_key(s));
        bp(s, 0x28, 1u << 3);
        bp(s, 0x10, 1u | 1u << 9 | 2u << 11);  // bt 1: no such indirect stage, no matrix applied
        CHECK_NOTHROW((void)gx::make_pixel_key(s));
    }
    SUBCASE("matrix id 3 on a missing indirect stage applies no matrix") {
        bp(s, 0x10, 1u << 9 | 3u << 11);
        CHECK_NOTHROW((void)gx::make_pixel_key(s));
    }
}

TEST_CASE("bump alpha is a raster channel") {
    gx::State s;
    bp(s, 0xC0, cc(kCZero, kCZero, kCZero, kCRasColor));
    SUBCASE("bump alpha") {
        bp(s, 0x28, 5u << 7);
        CHECK(gx::make_pixel_key(s).stage[0].ras == 5);
    }
    SUBCASE("normalized bump alpha") {
        bp(s, 0x28, 6u << 7);
        CHECK(gx::make_pixel_key(s).stage[0].ras == 6);
    }
    SUBCASE("channel 3 is still invalid") {
        bp(s, 0x28, 3u << 7);
        CHECK_THROWS_AS((void)gx::make_pixel_key(s), gx::GxError);
    }
}

TEST_CASE("blend state follows Dolphin's BlendingState::Generate") {
    gx::State s = with_viewport();
    bp(s, 0xF3, 7u << 16 | 7u << 19);  // alpha test passes
    SUBCASE("source alpha blending on an RGB8 EFB: no alpha writes, no destination alpha") {
        bp(s, 0x41, 1u | 1u << 3 | 1u << 4 | 4u << 8 | 7u << 5);  // src SrcAlpha, dst InvDstAlpha
        const auto b = gx::draw_state(s).blend;
        CHECK(b.enable);
        CHECK(b.src == gx::BlendFactor::SrcAlpha);
        CHECK(b.dst == gx::BlendFactor::Zero);  // InvDstAlpha without alpha: zero
        CHECK(b.color_update);
        CHECK_FALSE(b.alpha_update);
        CHECK(b.src_alpha == gx::BlendFactor::Zero);  // alpha not written
        CHECK(b.dst_alpha == gx::BlendFactor::One);
    }
    SUBCASE("colour factors become alpha factors for alpha on RGBA6") {
        bp(s, 0x43, 1);
        bp(s, 0x41, 1u | 1u << 3 | 1u << 4 | 2u << 8 | 3u << 5);  // src DstClr, dst InvSrcClr
        const auto b = gx::draw_state(s).blend;
        CHECK(b.src == gx::BlendFactor::Color);
        CHECK(b.dst == gx::BlendFactor::InvColor);
        CHECK(b.src_alpha == gx::BlendFactor::DstAlpha);
        CHECK(b.dst_alpha == gx::BlendFactor::InvSrcAlpha);
        CHECK(b.alpha_update);
        bp(s, 0x42, 1u << 8);  // constant alpha: written as is
        const auto c = gx::draw_state(s).blend;
        CHECK(c.src_alpha == gx::BlendFactor::One);
        CHECK(c.dst_alpha == gx::BlendFactor::Zero);
    }
    SUBCASE("subtract") {
        bp(s, 0x41, 1u | 1u << 3 | 1u << 11);
        const auto b = gx::draw_state(s).blend;
        CHECK(b.enable);
        CHECK(b.subtract);
        CHECK(b.src == gx::BlendFactor::One);
        CHECK(b.dst == gx::BlendFactor::One);
    }
    SUBCASE("logic ops: no-op only masks, others are logic ops") {
        bp(s, 0x41, 2u | 1u << 3 | 5u << 12);
        auto b = gx::draw_state(s).blend;
        CHECK_FALSE(b.logic_op);
        CHECK_FALSE(b.color_update);
        bp(s, 0x41, 2u | 1u << 3 | 6u << 12);
        b = gx::draw_state(s).blend;
        CHECK(b.logic_op);
        CHECK(b.logic_mode == 6);
        CHECK(b.color_update);
        CHECK(gx::draw_state(s).pixel.logic_op);
    }
    SUBCASE("an alpha test that always fails writes nothing") {
        bp(s, 0x41, 1u << 3 | 1u << 4);
        bp(s, 0xF3, 0);
        const auto b = gx::draw_state(s).blend;
        CHECK_FALSE(b.color_update);
        CHECK_FALSE(b.alpha_update);
    }
}
