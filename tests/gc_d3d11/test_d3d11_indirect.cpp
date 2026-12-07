// Indirect texturing on WARP: exact texels against a C++ model of Dolphin's integer indirect
// arithmetic (PixelShaderGen.cpp WriteStage and the indirect lookups of
// GeneratePixelShaderCode, master, read 2026-12-02).
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"

namespace gx = ezy::gc::gx;

namespace {

constexpr unsigned kCZero = 15, kCTex = 8, kCRas = 10;
constexpr unsigned kAZero = 7, kATex = 4;
constexpr std::uint32_t cc(unsigned a, unsigned b, unsigned c, unsigned d) {
    return a << 12 | b << 8 | c << 4 | d | 1u << 19;
}
constexpr std::uint32_t ac(unsigned a, unsigned b, unsigned c, unsigned d) {
    return a << 13 | b << 10 | c << 7 | d << 4 | 1u << 19;
}

std::uint32_t rgba(int r, int g, int b, int a) {
    return static_cast<std::uint32_t>(r & 255) | static_cast<std::uint32_t>(g & 255) << 8 |
           static_cast<std::uint32_t>(b & 255) << 16 | static_cast<std::uint32_t>(a & 255) << 24;
}

// BP 0x10 + n (BPMemory.h TevStageIndirect).
struct Cmd {
    unsigned bt = 0, fmt = 0, bias = 0, bs = 0, matrix = 0, id = 0, sw = 0, tw = 0, addprev = 0;
    [[nodiscard]] std::uint32_t value() const {
        return bt | fmt << 2 | bias << 4 | bs << 7 | matrix << 9 | id << 11 | sw << 13 | tw << 16 | addprev << 20;
    }
};

// The model: one stage's indirect operation (WriteStage), given the indirect texel `ind`
// ({alpha, blue, green}, Dolphin's .abg), the stage's fixed-point coordinate and the previous
// tevcoord.
std::array<int, 2> model_stage(const Cmd& c, unsigned ind_stages, std::array<int, 3> ind, std::array<int, 2> uv,
                               std::array<int, 2> prev, const gx::PixelConstants& k) {
    std::array<int, 2> trans{0, 0};
    if (c.bt < ind_stages && c.matrix != 0) {
        static constexpr int kShift[4] = {0, 3, 4, 5};
        std::array<int, 3> crd{ind[0] >> kShift[c.fmt], ind[1] >> kShift[c.fmt], ind[2] >> kShift[c.fmt]};
        const int add = c.fmt == 0 ? -128 : 1;
        for (unsigned f = 0; f < 3; ++f) {
            if ((c.bias >> f & 1) != 0) crd[f] += add;
        }
        const auto& m0 = k.ind_matrix[2 * (c.matrix - 1)];
        const auto& m1 = k.ind_matrix[2 * (c.matrix - 1) + 1];
        if (c.id == 0) {
            trans = {(m0[0] * crd[0] + m0[1] * crd[1] + m0[2] * crd[2]) >> 3,
                     (m1[0] * crd[0] + m1[1] * crd[1] + m1[2] * crd[2]) >> 3};
        } else {
            const int f = c.id == 1 ? crd[0] : crd[1];
            trans = {(uv[0] * f) >> 8, (uv[1] * f) >> 8};
        }
        for (auto& t : trans) t = m0[3] >= 0 ? t >> m0[3] : t * (1 << -m0[3]);
    }
    const auto wrap = [](int v, unsigned w) {
        if (w == 0) return v;
        if (w >= 6) return 0;
        return v & (((256 >> (w - 1)) << 7) - 1);
    };
    std::array<int, 2> out{wrap(uv[0], c.sw) + trans[0], wrap(uv[1], c.tw) + trans[1]};
    if (c.addprev != 0) out = {prev[0] + out[0], prev[1] + out[1]};
    for (auto& v : out) v = static_cast<int>(static_cast<std::uint32_t>(v) << 8) >> 8;  // s24
    return out;
}

constexpr int kCoordSize = 64;  // the coordinate texture: 64 x 64 on map 0

// The texel of the coordinate texture that tevcoord hits (point sampling, clamp).
std::array<int, 2> texel_at(std::array<int, 2> tevcoord) {
    const auto t = [](int v) { return std::clamp(v >= 0 ? v / 128 : -1, 0, kCoordSize - 1); };
    return {t(tevcoord[0]), t(tevcoord[1])};
}

struct Indirect {
    std::unique_ptr<gx::Backend> backend = gx::make_d3d11_backend(true);
    gx::DrawState draw;
    std::array<gx::ClipVertex, 6> quad{};
    std::vector<std::uint32_t> ind_texels;  // the indirect texture on map 1
    int ind_w = 1, ind_h = 1;

    Indirect() {
        // Texcoord 0 runs over the EFB in pixels: pixel (x, y) samples s = x + 0.5, t = y + 0.5,
        // so fixpoint_uv0 = (128x + 64, 128y + 64), the texel centres.
        constexpr float corners[6][2]{{-1, 1}, {1, 1}, {-1, -1}, {-1, -1}, {1, 1}, {1, -1}};
        for (std::size_t i = 0; i < quad.size(); ++i) {
            quad[i].pos[0] = corners[i][0];
            quad[i].pos[1] = corners[i][1];
            quad[i].pos[3] = 1;
            quad[i].tex[0][0] = (corners[i][0] + 1) / 2 * static_cast<float>(gx::kEfbWidth);
            quad[i].tex[0][1] = (1 - corners[i][1]) / 2 * static_cast<float>(gx::kEfbHeight);
            quad[i].tex[0][2] = 1;
        }
        draw.blend.alpha_update = false;
        std::vector<std::uint32_t> coords(kCoordSize * kCoordSize);
        for (int y = 0; y < kCoordSize; ++y) {
            for (int x = 0; x < kCoordSize; ++x) coords[static_cast<std::size_t>(y * kCoordSize + x)] = rgba(4 * x, 4 * y, 0, 255);
        }
        draw.textures[0] = backend->texture({}, kCoordSize, kCoordSize, coords);
        draw.constants.texdims[0] = {kCoordSize, kCoordSize, 1, 1};
        draw.pixel.texgens = 1;
        draw.pixel.stages = 1;
        draw.pixel.stage[0].texture = true;
        draw.pixel.stage[0].texmap = 0;
        draw.pixel.stage[0].texcoord = 0;
        draw.pixel.stage[0].color = cc(kCZero, kCZero, kCZero, kCTex);
        draw.pixel.stage[0].alpha = ac(kAZero, kAZero, kAZero, kATex);
        // Indirect stage 0 reads map 1 with coordinate 0.
        draw.pixel.ind_stages = 1;
        draw.pixel.indirect[0] = {true, 1, 0};
    }
    // The indirect texture: texel (x, y) = {alpha, blue, green} from `f`.
    template <typename F>
    void indirect_texture(int w, int h, F f) {
        ind_w = w, ind_h = h;
        ind_texels.assign(static_cast<std::size_t>(w * h), 0);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const std::array<int, 3> abg = f(x, y);
                ind_texels[static_cast<std::size_t>(y * w + x)] = rgba(0, abg[2], abg[1], abg[0]);
            }
        }
        draw.textures[1] = backend->texture({}, w, h, ind_texels);
        draw.constants.texdims[1] = {w, h, 1, 1};
    }
    // The indirect texel indirect stage 0 reads at pixel (x, y), with RAS1_SS0's scale.
    [[nodiscard]] std::array<int, 3> ind_at(int x, int y) const {
        const auto& s = draw.constants.ind_scale[0];
        const int tx = std::clamp(((128 * x + 64) >> s[0]) / 128, 0, ind_w - 1);
        const int ty = std::clamp(((128 * y + 64) >> s[1]) / 128, 0, ind_h - 1);
        const std::uint32_t t = ind_texels[static_cast<std::size_t>(ty * ind_w + tx)];
        return {static_cast<int>(t >> 24), static_cast<int>(t >> 16 & 255), static_cast<int>(t >> 8 & 255)};
    }
    // Matrix k: rows {ma, mc, me} and {mb, md, mf} with the shift 17 - scale.
    void matrix(unsigned k, std::array<int, 3> row0, std::array<int, 3> row1, int scale) {
        draw.constants.ind_matrix[2 * k] = {row0[0], row0[1], row0[2], 17 - scale};
        draw.constants.ind_matrix[2 * k + 1] = {row1[0], row1[1], row1[2], 17 - scale};
    }
    void read(std::vector<std::uint32_t>& px, gx::Rect r) {
        backend->draw(draw, quad);
        px.resize(static_cast<std::size_t>(r.width * r.height));
        backend->read_color(r, px);
    }
    // Draws and checks the 4 x 4 block at (x0, y0): each pixel names the coordinate texel
    // `expect(x, y)` gives.
    template <typename F>
    void check_block(int x0, int y0, F expect) {
        std::vector<std::uint32_t> px;
        read(px, gx::Rect{x0, y0, 4, 4});
        for (int y = 0; y < 4; ++y) {
            for (int x = 0; x < 4; ++x) {
                const std::array<int, 2> t = texel_at(expect(x0 + x, y0 + y));
                CAPTURE(x0 + x);
                CAPTURE(y0 + y);
                CHECK((px[static_cast<std::size_t>(y * 4 + x)] & 0xFFFFFF) == rgba(4 * t[0], 4 * t[1], 0, 0));
            }
        }
    }
    // One stage with command `c` against the model.
    void check_one(const Cmd& c, int x0, int y0) {
        draw.pixel.stage[0].indirect = c.value();
        check_block(x0, y0, [&](int x, int y) {
            return model_stage(c, draw.pixel.ind_stages, ind_at(x, y), {128 * x + 64, 128 * y + 64}, {0, 0},
                               draw.constants);
        });
    }
};

}  // namespace

TEST_CASE("WARP indirect: static matrix") {
    Indirect t;
    // ITF_8 with the S and T bias (-128): crd = (alpha - 128, blue - 128, green).
    t.indirect_texture(1, 1, [](int, int) { return std::array<int, 3>{128 + 4, 128 - 8, 0}; });
    // Matrix 1 (rows 2 and 3); matrix 0 holds garbage that must not be read.
    t.matrix(0, {77, -33, 5}, {-200, 1, 9}, 3);
    SUBCASE("a right shift") {
        // 512 * 4 >> 3 = 256, >> 1 = 128: one texel right; 512 * -8 >> 3 >> 1 = -256: two up.
        t.matrix(1, {512, 0, 0}, {0, 512, 0}, 16);
        t.check_one({.bias = 3, .matrix = 2}, 8, 8);
    }
    SUBCASE("a left shift (17 - scale < 0)") {
        t.indirect_texture(1, 1, [](int, int) { return std::array<int, 3>{128 + 2, 128 - 1, 0}; });
        // 512 * 2 >> 3 = 128, << 2 = 512: four texels right; -64 << 2 = -256: two up.
        t.matrix(1, {512, 0, 0}, {0, 512, 0}, 19);
        t.check_one({.bias = 3, .matrix = 2}, 8, 8);
    }
}

TEST_CASE("WARP indirect: format, bias and coordinate scale") {
    Indirect t;
    // RAS1_SS0 ss0 = ts0 = 1: the indirect texture is read at half the coordinate, one texel
    // per two pixels.
    t.draw.constants.ind_scale[0] = {1, 1, 0, 0};
    // Rows {256, 0, 256} and {0, 256, 0}, shift -2: 32 * crd << 2 = 128 * crd, whole texels.
    t.matrix(0, {256, 0, 256}, {0, 256, 0}, 19);
    SUBCASE("ITF_5 with the +1 bias on S, T and U") {
        // crd = (i + 1, j + 1, 2 + 1): the low 3 bits are dropped.
        t.indirect_texture(16, 16, [](int i, int j) { return std::array<int, 3>{i * 8 | 5, j * 8 | 3, 2 * 8 | 7}; });
        t.check_one({.fmt = 1, .bias = 7, .matrix = 1}, 8, 8);
    }
    SUBCASE("ITF_3 with the +1 bias on S and T") {
        t.indirect_texture(8, 8, [](int i, int j) { return std::array<int, 3>{i << 5 | 17, j << 5 | 9, 255}; });
        t.check_one({.fmt = 3, .bias = 3, .matrix = 1}, 8, 8);
    }
}

TEST_CASE("WARP indirect: dynamic S and T matrices") {
    Indirect t;
    // (128x + 64) * 128 >> 8 << 2 = 256x + 128, plus the coordinate: 384x + 192, texel 3x + 1.
    t.matrix(0, {0, 0, 0}, {0, 0, 0}, 19);
    SUBCASE("S scales by the alpha") {
        t.indirect_texture(1, 1, [](int, int) { return std::array<int, 3>{128, 0, 0}; });
        t.check_one({.matrix = 1, .id = 1}, 8, 8);
        t.check_one({.matrix = 1, .id = 2}, 8, 8);  // T reads blue = 0: no offset
    }
    SUBCASE("T scales by the blue") {
        t.indirect_texture(1, 1, [](int, int) { return std::array<int, 3>{0, 128, 0}; });
        t.check_one({.matrix = 1, .id = 2}, 8, 8);
    }
}

TEST_CASE("WARP indirect: wrap 256, 16 and 0") {
    Indirect t;
    t.indirect_texture(1, 1, [](int, int) { return std::array<int, 3>{0, 0, 0}; });
    // Pixel 300 wraps to 44; without the wrap it would clamp to texel 63.
    t.check_one({.sw = 1, .tw = 6}, 300, 8);
    t.check_one({.sw = 5, .tw = 0}, 40, 8);  // 40 & 15 = 8
}

TEST_CASE("WARP indirect: add previous") {
    Indirect t;
    t.indirect_texture(1, 1, [](int, int) { return std::array<int, 3>{128 + 4, 128, 0}; });
    t.matrix(0, {512, 0, 0}, {0, 512, 0}, 17);  // 512 * 4 >> 3 = 256: two texels right
    // Stage 0 moves the coordinate and samples nothing; stage 1 adds its own offset to it and
    // samples, its own coordinate wrapped to 0.
    const Cmd first{.bias = 3, .matrix = 1};
    const Cmd second{.bias = 3, .matrix = 1, .sw = 6, .tw = 6, .addprev = 1};
    t.draw.pixel.stages = 2;
    t.draw.pixel.stage[1] = t.draw.pixel.stage[0];
    t.draw.pixel.stage[0].texture = false;
    t.draw.pixel.stage[0].color = cc(kCZero, kCZero, kCZero, kCZero);
    t.draw.pixel.stage[0].alpha = ac(kAZero, kAZero, kAZero, kAZero);
    t.draw.pixel.stage[0].indirect = first.value();
    t.draw.pixel.stage[1].indirect = second.value();
    t.check_block(8, 8, [&](int x, int y) {
        const std::array<int, 2> uv{128 * x + 64, 128 * y + 64};
        const auto ind = t.ind_at(x, y);
        const auto p = model_stage(first, 1, ind, uv, {0, 0}, t.draw.constants);
        return model_stage(second, 1, ind, uv, p, t.draw.constants);
    });
}

TEST_CASE("WARP indirect: a missing indirect stage only wraps") {
    Indirect t;
    t.indirect_texture(1, 1, [](int, int) { return std::array<int, 3>{255, 255, 255}; });
    t.matrix(0, {512, 0, 0}, {0, 512, 0}, 17);
    // bt 1 with one indirect stage: no offset, but the wrap applies (pixel 300 -> 44).
    t.check_one({.bt = 1, .matrix = 1, .sw = 1}, 300, 8);
}

TEST_CASE("WARP indirect: bump alpha") {
    Indirect t;
    t.indirect_texture(1, 1, [](int, int) { return std::array<int, 3>{0xB7, 0x5D, 0x2F}; });
    auto& s0 = t.draw.pixel.stage[0];
    s0.texture = false;
    s0.color = cc(kCZero, kCZero, kCZero, kCRas);
    s0.alpha = ac(kAZero, kAZero, kAZero, kAZero);
    s0.ras = 5;
    const auto grey = [&]() {
        std::vector<std::uint32_t> px;
        t.read(px, gx::Rect{8, 8, 1, 1});
        return px[0] & 0xFFFFFF;
    };
    const auto bump = [](int v) { return rgba(v, v, v, 0); };
    SUBCASE("S with ITF_8, T with ITF_5, U with ITF_4") {
        s0.indirect = Cmd{.bs = 1}.value();
        CHECK(grey() == bump(0xB7 & 248));
        s0.indirect = Cmd{.fmt = 1, .bs = 2}.value();
        CHECK(grey() == bump((0x5D << 5) & 248));
        s0.indirect = Cmd{.fmt = 2, .bs = 3}.value();
        CHECK(grey() == bump((0x2F << 4) & 248));
    }
    SUBCASE("normalized") {
        s0.ras = 6;
        s0.indirect = Cmd{.bs = 1}.value();
        CHECK(grey() == bump(0xB0 | 0xB0 >> 5));
    }
    SUBCASE("a later stage without bump alpha keeps the value") {
        t.draw.pixel.stages = 2;
        s0.indirect = Cmd{.bs = 1}.value();
        t.draw.pixel.stage[1] = s0;
        t.draw.pixel.stage[1].indirect = 0;
        CHECK(grey() == bump(0xB0));
    }
}
