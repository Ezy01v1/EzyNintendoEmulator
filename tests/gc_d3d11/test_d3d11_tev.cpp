// The TEV, alpha test, blending and EFB formats on WARP: exact pixel values against Dolphin's
// integer TEV (PixelShaderGen.cpp WriteTevRegular / WriteStage) and its blend and colour output.
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <random>
#include <ranges>
#include <string>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"
#include "gc/gx_d3d11/hlsl_gen.hpp"

namespace gx = ezy::gc::gx;

namespace {

// Combiner fields.
constexpr unsigned kCPrev = 0, kAPrevC = 1, kC0 = 2, kA0C = 3, kC1 = 4, kC2 = 6, kCRas = 10, kCOne = 12, kCKonst = 14,
                   kCZero = 15;
constexpr unsigned kAPrev = 0, kA0 = 1, kA1 = 2, kA2 = 3, kARas = 5, kAKonst = 6, kAZero = 7;
struct Op {
    unsigned bias = 0, op = 0, clamp = 1, scale = 0, dest = 0;
};
constexpr std::uint32_t cc(unsigned a, unsigned b, unsigned c, unsigned d, Op o = {}) {
    return a << 12 | b << 8 | c << 4 | d | o.bias << 16 | o.op << 18 | o.clamp << 19 | o.scale << 20 | o.dest << 22;
}
constexpr std::uint32_t ac(unsigned a, unsigned b, unsigned c, unsigned d, Op o = {}) {
    return a << 13 | b << 10 | c << 7 | d << 4 | o.bias << 16 | o.op << 18 | o.clamp << 19 | o.scale << 20 | o.dest << 22;
}

// Dolphin's regular TEV stage for one channel (WriteTevRegular), then the stage clamp.
int regular(int a, int b, int c, int d, Op o) {
    a &= 255, b &= 255, c &= 255;
    const int bias = o.bias == 1 ? 128 : o.bias == 2 ? -128 : 0;
    const int left = o.scale == 1 ? 1 : o.scale == 2 ? 2 : 0;
    const int lerp_bias = o.scale == 3 ? 0 : (o.op == 0 ? 128 : 127);
    const int lerp = ((((a << 8) + (b - a) * (c + (c >> 7))) << left) + lerp_bias) >> 8;
    int r = ((d + bias) << left) + (o.op == 0 ? lerp : -lerp);
    if (o.scale == 3) r >>= 1;
    return o.clamp != 0 ? std::clamp(r, 0, 255) : std::clamp(r, -1024, 1023);
}

std::uint32_t rgba(int r, int g, int b, int a) {
    return static_cast<std::uint32_t>(r & 255) | static_cast<std::uint32_t>(g & 255) << 8 |
           static_cast<std::uint32_t>(b & 255) << 16 | static_cast<std::uint32_t>(a & 255) << 24;
}

struct Tev {
    std::unique_ptr<gx::Backend> backend = gx::make_d3d11_backend(true);
    gx::DrawState draw;
    std::array<gx::ClipVertex, 6> quad{};

    Tev() {
        constexpr float corners[6][2]{{-1, 1}, {1, 1}, {-1, -1}, {-1, -1}, {1, 1}, {1, -1}};
        for (std::size_t i = 0; i < quad.size(); ++i) {
            quad[i].pos[0] = corners[i][0];
            quad[i].pos[1] = corners[i][1];
            quad[i].pos[3] = 1;
        }
        draw.blend.alpha_update = false;  // an RGB8 EFB keeps no alpha
    }
    // Raster colour 0 (8-bit channels).
    void color0(int r, int g, int b, int a) {
        for (auto& v : quad) {
            v.color[0][0] = static_cast<float>(r) / 255.0f, v.color[0][1] = static_cast<float>(g) / 255.0f;
            v.color[0][2] = static_cast<float>(b) / 255.0f, v.color[0][3] = static_cast<float>(a) / 255.0f;
        }
    }
    // One stage computing `color`/`alpha`; a second stage copies the alpha result to RGB when
    // `alpha_to_rgb` so it reads back exactly.
    void stages(std::uint32_t color, std::uint32_t alpha, bool alpha_to_rgb = false) {
        draw.pixel.stages = alpha_to_rgb ? 2 : 1;
        draw.pixel.stage[0].color = color;
        draw.pixel.stage[0].alpha = alpha;
        if (alpha_to_rgb) {
            draw.pixel.stage[1] = gx::TevStageKey{};
            draw.pixel.stage[1].color = cc(kCZero, kCZero, kCZero, kAPrevC);
            draw.pixel.stage[1].alpha = ac(kAZero, kAZero, kAZero, kAPrev);
        }
    }
    std::uint32_t run(int x = 5, int y = 5) {
        backend->draw(draw, quad);
        std::array<std::uint32_t, 1> px{};
        backend->read_color({x, y, 1, 1}, px);
        return px[0];
    }
    std::uint32_t rgb(int x = 5, int y = 5) { return run(x, y) & 0xFFFFFF; }
};

}  // namespace

TEST_CASE("TEV modulate, add, compare and konst give Dolphin's integer results") {
    Tev t;
    t.color0(0, 0, 0, 255);
    // a in c0, b in c1, c in c2, d in prev's start value.
    t.draw.constants.colors[1] = {200, 128, 255, 0};
    t.draw.constants.colors[2] = {100, 128, 255, 0};
    t.draw.constants.colors[3] = {30, 200, 1, 0};
    t.draw.constants.colors[0] = {40, -100, 250, 0};
    const auto expect = [&](unsigned a, unsigned b, unsigned c, unsigned d, Op o) {
        const auto& k = t.draw.constants.colors;
        const auto in = [&](unsigned arg, int ch) {
            return arg == kC0 ? k[1][ch] : arg == kC1 ? k[2][ch] : arg == kC2 ? k[3][ch] : arg == kCPrev ? k[0][ch]
                 : arg == kCOne ? 255 : 0;
        };
        int out[3];
        for (int ch = 0; ch < 3; ++ch) out[ch] = regular(in(a, ch), in(b, ch), in(c, ch), in(d, ch), o) & 255;
        return rgba(out[0], out[1], out[2], 0);
    };
    const auto check = [&](unsigned a, unsigned b, unsigned c, unsigned d, Op o) {
        t.stages(cc(a, b, c, d, o), ac(kAZero, kAZero, kAZero, kAZero));
        const auto got = t.rgb();
        CHECK(got == expect(a, b, c, d, o));
        return got;
    };

    // Modulate b * c: (200 * 100 + 128) >> 8 = 78; c = 128 counts as 129: (128 * 129 + 128) >> 8 = 65;
    // c = 255 counts as 256: 255.
    CHECK(check(kCZero, kC0, kC1, kCZero, {}) == rgba(78, 65, 255, 0));
    // Add with +128 bias, clamped: 40 + 128, -100 + 128, 250 + 128 -> 255.
    CHECK(check(kCZero, kCZero, kCZero, kCPrev, {.bias = 1}) == rgba(168, 28, 255, 0));
    // Lerp a -> b by c with d added: d + ((a << 8) + (b - a) * c' + 128) >> 8.
    check(kC0, kC1, kC2, kCPrev, {});
    // Subtract uses a lerp bias of 127.
    check(kCZero, kC0, kC1, kCOne, {.op = 1});
    // Scale 2 and 4 move inside the lerp; divide by 2 drops the rounding bias.
    check(kC0, kC1, kC2, kCPrev, {.scale = 1});
    check(kC0, kC1, kC2, kCPrev, {.scale = 2});
    check(kC0, kC1, kC2, kCPrev, {.scale = 3});
    // Unclamped: -100 - 128 = -228 stays signed, then the last stage keeps the low 8 bits (28).
    CHECK(check(kCZero, kCZero, kCZero, kCPrev, {.bias = 2, .clamp = 0}) == rgba(168, 28, 122, 0));

    // Compare modes (bias 3): d + (a OP b ? c : 0). Scale picks R8, GR16, BGR24, RGB8; op GT/EQ.
    t.draw.constants.colors[1] = {10, 20, 30, 0};  // a
    t.draw.constants.colors[2] = {10, 5, 40, 0};   // b
    t.draw.constants.colors[3] = {7, 8, 9, 0};     // c
    t.draw.constants.colors[0] = {1, 2, 3, 0};     // d
    const auto compare = [&](unsigned mode, unsigned eq) {
        t.stages(cc(kC0, kC1, kC2, kCPrev, {.bias = 3, .op = eq, .scale = mode}), ac(kAZero, kAZero, kAZero, kAZero));
        return t.rgb();
    };
    CHECK(compare(0, 0) == rgba(1, 2, 3, 0));     // R8: 10 > 10 is false
    CHECK(compare(0, 1) == rgba(8, 10, 12, 0));   // R8: 10 == 10
    CHECK(compare(1, 0) == rgba(8, 10, 12, 0));   // GR16: 20 * 256 + 10 > 5 * 256 + 10
    CHECK(compare(2, 0) == rgba(1, 2, 3, 0));     // BGR24: blue 30 < 40 decides
    CHECK(compare(3, 0) == rgba(1, 10, 3, 0));    // RGB8: per channel, only green is greater
    CHECK(compare(3, 1) == rgba(8, 2, 3, 0));     // RGB8 equal: only red

    // Konst: the 7/8 fraction (223) and K1's green spread to RGB.
    t.draw.constants.konst[1] = {11, 22, 33, 44};
    t.draw.pixel.stage[0].konst_color = 1;
    t.stages(cc(kCZero, kCZero, kCZero, kCKonst), ac(kAZero, kAZero, kAZero, kAZero));
    CHECK(t.rgb() == rgba(223, 223, 223, 0));
    t.draw.pixel.stage[0].konst_color = 0x15;  // K1_G
    CHECK(t.rgb() == rgba(22, 22, 22, 0));
    t.draw.pixel.stage[0].konst_color = 0x0D;  // K1 rgb
    CHECK(t.rgb() == rgba(11, 22, 33, 0));

    // The alpha combiner, read back through RGB: A1 (128) times K1's alpha (44) is
    // (128 * 44 + 128) >> 8 = 22.
    t.draw.constants.colors[2] = {0, 0, 0, 128};
    t.draw.pixel.stage[0].konst_alpha = 0x1D;  // K1_A
    t.stages(cc(kCZero, kCZero, kCZero, kCZero), ac(kAZero, kA1, kAKonst, kAZero), true);
    CHECK(t.rgb() == rgba(22, 22, 22, 0));
    // A8 compare: A0 (77) > A2 (70) ? A1 : 0, plus 5 in prev.
    t.draw.constants.colors[1] = {0, 0, 0, 77};
    t.draw.constants.colors[3] = {0, 0, 0, 70};
    t.draw.constants.colors[0] = {0, 0, 0, 5};
    t.stages(cc(kCZero, kCZero, kCZero, kCZero), ac(kA0, kA2, kA1, kAPrev, {.bias = 3, .scale = 3}), true);
    CHECK(t.rgb() == rgba(133, 133, 133, 0));

    // Raster colour with a swap table (r <- b, g <- g, b <- r).
    t.color0(10, 20, 30, 255);
    t.draw.pixel.stage[0].ras_swap = {2, 1, 0, 3};
    t.stages(cc(kCZero, kCZero, kCZero, kCRas), ac(kAZero, kAZero, kAZero, kARas));
    CHECK(t.rgb() == rgba(30, 20, 10, 0));
    // A stage writing c1 while the last stage's result goes out from its destination.
    t.draw.pixel.stage[0].ras_swap = {0, 1, 2, 3};
    t.stages(cc(kCZero, kCZero, kCZero, kCRas, {.dest = 2}), ac(kAZero, kAZero, kAZero, kARas, {.dest = 2}));
    CHECK(t.rgb() == rgba(10, 20, 30, 0));
}

TEST_CASE("TEV samples a texture through its coordinate scale and swap") {
    Tev t;
    const std::array<std::uint32_t, 2> texels{rgba(200, 100, 50, 255), rgba(1, 2, 3, 255)};
    t.draw.textures[3] = t.backend->texture({}, 2, 1, texels);
    t.draw.pixel.texgens = 3;
    t.draw.pixel.stage[0].texture = true;
    t.draw.pixel.stage[0].texmap = 3;
    t.draw.pixel.stage[0].texcoord = 2;
    t.draw.pixel.stage[0].tex_swap = {1, 0, 2, 3};
    t.draw.constants.texdims[3] = {2, 1, 1, 1};  // map 3: 2 x 1
    t.draw.constants.texdims[2] = {1, 1, 2, 1};  // coordinate 2: scale 2 x 1
    for (auto& v : t.quad) v.tex[2][0] = 0.25f, v.tex[2][1] = 0.5f, v.tex[2][2] = 1;  // texel 0
    t.stages(cc(kCZero, kCZero, kCZero, 8), ac(kAZero, kAZero, kAZero, 4));
    CHECK(t.rgb() == rgba(100, 200, 50, 0));
    for (auto& v : t.quad) v.tex[2][0] = 1.5f, v.tex[2][2] = 2;  // projective: s / q = 0.75, texel 1
    CHECK(t.rgb() == rgba(2, 1, 3, 0));
    t.draw.textures[3] = {};
    CHECK_THROWS_AS(t.run(), gx::BackendError);  // a sampling stage needs its texture
}

TEST_CASE("alpha compare with AND/OR/XOR/XNOR discards") {
    Tev t;
    t.draw.pixel.alpha_test = true;
    t.draw.pixel.alpha_comp0 = 4;  // Greater than ref0
    t.draw.pixel.alpha_comp1 = 1;  // Less than ref1
    t.draw.constants.alpha = {100, 50, 0, 0};
    const auto passes = [&](unsigned logic, int alpha) {
        t.backend->clear({0, 0, gx::kEfbWidth, gx::kEfbHeight}, rgba(1, 1, 1, 0), 0, true, true, false);
        t.draw.pixel.alpha_logic = static_cast<std::uint8_t>(logic);
        t.color0(200, 200, 200, alpha);
        return t.rgb() == rgba(200, 200, 200, 0);
    };
    // alpha 150: > 100 true, < 50 false.  alpha 20: false, true.  alpha 75: false, false.
    CHECK_FALSE(passes(0, 150));
    CHECK(passes(1, 150));
    CHECK(passes(1, 20));
    CHECK_FALSE(passes(1, 75));
    CHECK(passes(2, 150));
    CHECK_FALSE(passes(3, 150));
    CHECK(passes(3, 75));
    t.draw.pixel.alpha_comp1 = 7;  // Always
    CHECK(passes(0, 101));
    CHECK_FALSE(passes(0, 100));
}

TEST_CASE("blend and logic op results") {
    Tev t;
    const gx::Rect all{0, 0, gx::kEfbWidth, gx::kEfbHeight};
    t.color0(200, 100, 50, 64);
    t.stages(cc(kCZero, kCZero, kCZero, kCRas), ac(kAZero, kAZero, kAZero, kARas));
    SUBCASE("source alpha over the destination") {
        t.backend->clear(all, rgba(0, 100, 200, 255), 0, true, true, false);
        t.draw.blend.enable = true;
        t.draw.blend.src = gx::BlendFactor::SrcAlpha;
        t.draw.blend.dst = gx::BlendFactor::InvSrcAlpha;
        // 200 * 64/255 = 50.2; 100; 50 * 64/255 + 200 * 191/255 = 162.4.
        CHECK(t.rgb() == rgba(50, 100, 162, 0));
    }
    SUBCASE("subtract: destination minus source") {
        t.backend->clear(all, rgba(100, 250, 60, 255), 0, true, true, false);
        t.draw.blend.enable = t.draw.blend.subtract = true;
        t.draw.blend.src = t.draw.blend.dst = gx::BlendFactor::One;
        CHECK(t.rgb() == rgba(0, 150, 10, 0));
    }
    SUBCASE("destination colour as the source factor") {
        t.backend->clear(all, rgba(255, 51, 0, 255), 0, true, true, false);
        t.draw.blend.enable = true;
        t.draw.blend.src = gx::BlendFactor::Color;
        t.draw.blend.dst = gx::BlendFactor::Zero;
        CHECK(t.rgb() == rgba(200, 20, 0, 0));
    }
    SUBCASE("logic ops on the integer colour") {
        t.draw.blend.logic_op = true;
        t.draw.pixel.logic_op = true;
        const auto logic = [&](std::uint8_t mode) {
            t.backend->clear(all, rgba(0x0F, 0xF0, 0x55, 255), 0, true, true, false);
            t.draw.blend.logic_mode = mode;
            return t.rgb();
        };
        // source (200, 100, 50) = (0xC8, 0x64, 0x32)
        CHECK(logic(0) == rgba(0, 0, 0, 0));                    // clear
        CHECK(logic(1) == rgba(0x08, 0x60, 0x10, 0));           // and
        CHECK(logic(2) == rgba(0xC0, 0x04, 0x22, 0));           // and reverse: s & ~d
        CHECK(logic(6) == rgba(0xC7, 0x94, 0x67, 0));           // xor
        CHECK(logic(12) == rgba(0x37, 0x9B, 0xCD, 0));          // copy inverted
        CHECK(logic(13) == rgba(0x3F, 0xFB, 0xDD, 0));          // or inverted: ~s | d
        CHECK(logic(15) == rgba(0xFF, 0xFF, 0xFF, 0));          // set
    }
    SUBCASE("constant destination alpha on RGBA6") {
        t.backend->clear(all, rgba(0, 0, 0, 0), 0, true, true, false);
        t.draw.pixel.rgba6 = t.draw.pixel.dst_alpha = true;
        t.draw.blend.alpha_update = true;
        t.draw.constants.alpha[3] = 0x80;
        // 0x80 >> 2 = 32 -> 32 * 255 / 63 = 129.5 -> 130
        CHECK((t.run() >> 24) == 130u);
    }
}

TEST_CASE("RGB565 and RGBA6 EFB formats quantise") {
    Tev t;
    t.stages(cc(kCZero, kCZero, kCZero, kCRas), ac(kAZero, kAZero, kAZero, kARas));
    t.color0(201, 3, 130, 77);
    t.draw.blend.alpha_update = true;
    SUBCASE("RGBA6: six bits per channel, expanded by the UNORM write") {
        t.draw.pixel.rgba6 = true;
        // 201 >> 2 = 50 -> 202.4; 3 >> 2 = 0; 130 >> 2 = 32 -> 129.5 -> 130; 77 >> 2 = 19 -> 76.9 -> 77.
        CHECK(t.run() == rgba(202, 0, 130, 77));
    }
    SUBCASE("RGBA6 with dither: Flipper's 2x2 Bayer offsets") {
        t.draw.pixel.rgba6 = t.draw.pixel.dither = true;
        // prev - (prev >> 6) = (198, 3, 128), plus (x ^ y) * 2 + y: +0 at (4, 4), +2 at (5, 4),
        // +3 at (4, 5); then >> 2 and the 6-bit expansion. Alpha is not dithered.
        CHECK(t.run(4, 4) == rgba(198, 0, 130, 77));  // 49 -> 198.3, 0, 32 -> 129.5
        CHECK(t.run(5, 4) == rgba(202, 4, 130, 77));  // (200, 5, 130) >> 2 = (50, 1, 32)
        CHECK(t.run(4, 5) == rgba(202, 4, 130, 77));  // (201, 6, 131) >> 2 = (50, 1, 32)
    }
    SUBCASE("RGB565 draws with eight bits (Dolphin: the copy rounds)") {
        t.draw.efb_format = gx::EfbFormat::RGB565_Z16;
        CHECK(t.rgb() == rgba(201, 3, 130, 0));
    }
}

namespace {
// Any valid key, of those make_pixel_key can give.
gx::PixelShaderKey random_key(std::mt19937& rng) {
    const auto pick = [&](unsigned n) { return static_cast<unsigned>(rng() % n); };
    gx::PixelShaderKey key;
    key.stages = static_cast<std::uint8_t>(1 + pick(16));
    key.texgens = static_cast<std::uint8_t>(pick(9));
    key.ind_stages = static_cast<std::uint8_t>(pick(5));
    for (unsigned j = 0; j < key.ind_stages; ++j) {
        key.indirect[j] = {pick(2) != 0, static_cast<std::uint8_t>(pick(8)),
                           static_cast<std::uint8_t>(key.texgens != 0 ? pick(key.texgens) : 0)};
    }
    for (unsigned n = 0; n < key.stages; ++n) {
        auto& s = key.stage[n];
        s.color = static_cast<std::uint32_t>(rng() & 0xFFFFFF);
        s.alpha = static_cast<std::uint32_t>(rng() & 0xFFFFF0);
        s.texture = key.texgens != 0 && pick(2) != 0;
        s.texmap = static_cast<std::uint8_t>(pick(8));
        s.texcoord = static_cast<std::uint8_t>(key.texgens != 0 ? pick(key.texgens) : 0);
        constexpr std::uint8_t ras[5]{0, 1, 5, 6, 7};
        s.ras = ras[pick(5)];
        // A valid indirect command: matrix_id 0-2 with a matrix, 0 without (make_pixel_key's checks).
        const unsigned matrix = pick(4), id = matrix != 0 ? pick(3) : 0;
        s.indirect = pick(3) == 0 ? 0u
                                  : static_cast<std::uint32_t>(pick(4) | pick(4) << 2 | pick(8) << 4 | pick(4) << 7 |
                                                               matrix << 9 | id << 11 | pick(8) << 13 |
                                                               pick(8) << 16 | pick(2) << 19 | pick(2) << 20);
        s.konst_color = static_cast<std::uint8_t>(pick(32));
        s.konst_alpha = static_cast<std::uint8_t>(pick(32));
        for (auto& c : s.ras_swap) c = static_cast<std::uint8_t>(pick(4));
        for (auto& c : s.tex_swap) c = static_cast<std::uint8_t>(pick(4));
        // As make_pixel_key: an active command (bs or a matrix) marks its indirect stage used.
        const unsigned bt = s.indirect & 3;
        if ((s.indirect >> 7 & 3) != 0 || matrix != 0) {
            if (bt < key.ind_stages && s.indirect != 0) key.indirect[bt].used = true;
        }
    }
    key.alpha_test = pick(2) != 0;
    key.alpha_comp0 = static_cast<std::uint8_t>(pick(8));
    key.alpha_comp1 = static_cast<std::uint8_t>(pick(8));
    key.alpha_logic = static_cast<std::uint8_t>(pick(4));
    key.early_z = pick(2) != 0;
    key.rgba6 = pick(2) != 0;
    key.dither = key.rgba6 && pick(2) != 0;
    key.dst_alpha = key.rgba6 && pick(2) != 0;
    constexpr std::uint8_t fog[6]{0, 2, 4, 5, 6, 7};
    key.fog = fog[pick(6)];
    key.fog_orthographic = pick(2) != 0;
    key.fog_range = pick(2) != 0;
    key.logic_op = pick(4) == 0;
    return key;
}
}  // namespace

TEST_CASE("every generated shader compiles") {
    std::mt19937 rng(20261202);
    for (int i = 0; i < 200; ++i) {
        const auto key = random_key(rng);
        const std::string hlsl = gx::d3d11::generate_pixel_shader(key);
        CAPTURE(hlsl);
        CHECK_NOTHROW((void)gx::d3d11::compile_pixel_shader(hlsl));
    }
}

TEST_CASE("WARP: the general shader draws what each key's own does") {
    std::mt19937 rng(20261225);
    const auto pick = [&](int from, int to) { return from + static_cast<int>(rng() % static_cast<unsigned>(to - from + 1)); };
    auto own = gx::make_d3d11_backend(true), general = gx::make_d3d11_backend(true, false, {}, 1, gx::PixelShaders::General);
    // A quad over 16 x 16 pixels with different values at each corner.
    constexpr int kSize = 16;
    gx::DrawState draw;
    draw.viewport = {0, 0, kSize, kSize, 0, 1};
    draw.scissor = {0, 0, kSize, kSize};
    for (std::size_t m = 0; m < 8; ++m) {
        std::vector<std::uint32_t> texels(32 * 32);
        for (auto& t : texels) t = static_cast<std::uint32_t>(rng());
        draw.textures[m] = own->texture({}, 32, 32, texels);
        REQUIRE(general->texture({}, 32, 32, texels).id == draw.textures[m].id);
    }
    int visible = 0;
    for (int i = 0; i < 300; ++i) {
        draw.pixel = random_key(rng);
        // Half of them with few stages, as in games: a long chain tends to end in one flat colour.
        if (i % 2 == 0) draw.pixel.stages = static_cast<std::uint8_t>(1 + draw.pixel.stages % 3);
        draw.blend.logic_op = draw.pixel.logic_op;
        draw.blend.logic_mode = 3;  // copy
        auto& k = draw.constants;
        for (auto* registers : {&k.colors, &k.konst})
            for (auto& c : *registers)
                for (auto& v : c) v = pick(-1024, 1023);
        k.alpha = {pick(0, 255), pick(0, 255), 0, pick(0, 255)};
        for (auto& d : k.texdims) d = {32, 32, pick(1, 32), pick(1, 32)};
        k.fog_color = {pick(0, 255), pick(0, 255), pick(0, 255), 0};
        k.fog_float = {static_cast<float>(pick(1, 200)) / 100.0f, static_cast<float>(pick(-50, 50)) / 100.0f, 0, 0};
        k.fog_int = {0, pick(0x900000, 0xFFFFFF), 0, pick(1, 4)};
        for (auto& s : k.ind_scale)
            for (auto& v : s) v = pick(0, 4);
        for (auto& row : k.ind_matrix) row = {pick(-1024, 1023), pick(-1024, 1023), pick(-1024, 1023), pick(-2, 17)};
        for (std::size_t n = 0; n < 11; ++n) k.fog_range[n] = 1.0f + static_cast<float>(n) / 16.0f;
        k.fog_range[11] = 8;
        constexpr float corners[6][2]{{-1, 1}, {1, 1}, {-1, -1}, {-1, -1}, {1, 1}, {1, -1}};
        std::array<gx::ClipVertex, 6> quad{};
        for (std::size_t v = 0; v < quad.size(); ++v) {
            const std::size_t corner = v < 3 ? v : v == 3 ? 2 : v == 4 ? 1 : 3;
            if (corner < v) {
                quad[v] = quad[corner];
                continue;
            }
            quad[v].pos[0] = corners[v][0], quad[v].pos[1] = corners[v][1];
            quad[v].pos[2] = static_cast<float>(pick(0, 100)) / 100.0f, quad[v].pos[3] = 1;
            for (auto& c : quad[v].color)
                for (auto& x : c) x = static_cast<float>(pick(0, 255)) / 255.0f;
            for (auto& t : quad[v].tex) t[0] = static_cast<float>(pick(-20, 20)) / 10.0f, t[1] = static_cast<float>(pick(-20, 20)) / 10.0f, t[2] = 1;
        }
        std::array<std::uint32_t, kSize * kSize> expected{}, got{};
        for (auto* b : {own.get(), general.get()}) {
            b->clear({0, 0, kSize, kSize}, 0x40302010, 0, true, true, true);
            b->draw(draw, quad);
        }
        own->read_color({0, 0, kSize, kSize}, expected);
        general->read_color({0, 0, kSize, kSize}, got);
        const auto different = std::ranges::count_if(std::views::iota(0, kSize * kSize), [&](int n) {
            return expected[static_cast<std::size_t>(n)] != got[static_cast<std::size_t>(n)];
        });
        CAPTURE(i);
        CAPTURE(gx::d3d11::generate_pixel_shader(draw.pixel));
        CHECK(different == 0);
        visible += std::ranges::any_of(expected, [&](std::uint32_t p) { return p != expected[0]; });
    }
    CHECK(visible > 100);  // the comparison is of pictures, not of blanks
}

TEST_CASE("WARP: a new key is drawn at once, and later with its own shader") {
    auto own = gx::make_d3d11_backend(true), background = gx::make_d3d11_backend(true, false, {}, 1, gx::PixelShaders::Background);
    background->profile.enabled = true;
    std::array<gx::ClipVertex, 3> triangle{};
    triangle[0].pos[0] = -1, triangle[0].pos[1] = 3, triangle[1].pos[0] = 3, triangle[1].pos[1] = -1;
    triangle[2].pos[0] = -1, triangle[2].pos[1] = -1;
    for (auto& v : triangle) {
        v.pos[3] = 1;
        v.color[0][0] = 0.2f, v.color[0][1] = 0.4f, v.color[0][2] = 0.6f, v.color[0][3] = 1;
    }
    gx::DrawState draw;
    const auto pixel = [&](gx::Backend& b) {
        std::array<std::uint32_t, 1> px{};
        b.draw(draw, triangle);
        b.read_color({5, 5, 1, 1}, px);
        return px[0];
    };
    // Until the general shader is there, a draw waits for its own.
    for (std::uint32_t c = 0; c < 400; ++c) {
        draw.pixel.stage[0].color = 0x080000 | (c % 16) << 12 | (c / 16 % 16) << 8 | 0xCA;
        CAPTURE(c);
        CHECK(pixel(*background) == pixel(*own));
        // Each key again, some draws after, when its own may have come.
        if (c > 20) {
            draw.pixel.stage[0].color = 0x080000 | ((c - 20) % 16) << 12 | ((c - 20) / 16 % 16) << 8 | 0xCA;
            CHECK(pixel(*background) == pixel(*own));
        }
    }
    CHECK(background->profile.shader.calls >= 256);
    CHECK(background->profile.shader_compile.calls < 256);
}
