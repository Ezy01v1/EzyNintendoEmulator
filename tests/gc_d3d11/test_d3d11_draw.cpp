// GX draws through the whole CPU pipeline (gx::transform, gx::assemble, gx::draw_state) on
// WARP: depth and scissor from the GX registers.
#include <doctest/doctest.h>

#include <array>
#include <bit>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/draw_state.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/primitives.hpp"
#include "gc/gx/texture_cache.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"

using namespace ezy::gc;
using gx::kEfbHeight;
using gx::kEfbWidth;

namespace {
void xf(gx::State& s, std::uint16_t addr, std::initializer_list<std::uint32_t> words) {
    const std::vector<std::uint32_t> v(words);
    s.load_xf(addr, v);
}
void xff(gx::State& s, std::uint16_t addr, std::initializer_list<float> floats) {
    std::vector<std::uint32_t> v;
    for (const float f : floats) v.push_back(std::bit_cast<std::uint32_t>(f));
    s.load_xf(addr, v);
}
void bp(gx::State& s, std::uint8_t reg, std::uint32_t value) { s.load_bp(std::uint32_t{reg} << 24 | value); }

// The EFB-sized viewport and scissor the SDK sets, an identity position matrix, an orthographic
// projection that passes x, y, z through (clip = (x, y, z, 1)), and one colour channel that is
// the vertex colour (material from the vertex, unlit: (c * 256) >> 8 = c), and the TEV below.
gx::State setup(std::span<const std::uint8_t> mem1 = {}) {
    gx::State s(mem1);
    xff(s, 0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
    xff(s, 0x101A, {320, -264, 16777215, 662, 606, 16777215});
    xff(s, 0x1020, {1, 0, 1, 0, 1, 0});
    xf(s, 0x1026, {1});
    xf(s, 0x1009, {1});
    xf(s, 0x100E, {1, 1, 1, 1});
    bp(s, 0x20, 342u << 12 | 342u);
    bp(s, 0x21, (342u + 639u) << 12 | (342u + 527u));
    bp(s, 0x59, 171u | 171u << 10);
    // The pixel pipeline the SDK sets up: one TEV stage passing the raster colour and alpha
    // (colour d = RASC, alpha d = RASA, clamped), swap table 0 the identity, an alpha test that
    // always passes, and colour and alpha updates on.
    bp(s, 0xC0, 0x08FFFA);
    bp(s, 0xC1, 0x08FFD0);
    bp(s, 0xF6, 0u | 1u << 2);
    bp(s, 0xF7, 2u | 3u << 2);
    bp(s, 0xF3, 7u << 16 | 7u << 19);
    bp(s, 0x41, 1u << 3 | 1u << 4);
    return s;
}

// A quad over the whole viewport at clip z (the GameCube's z / w, -1..0), in one colour.
void quad(gx::Backend& b, const gx::State& s, float z, std::uint32_t rgba) {
    std::vector<gx::LoadedVertex> v(4);
    const float corners[4][2] = {{-1, 1}, {1, 1}, {1, -1}, {-1, -1}};
    for (int i = 0; i < 4; ++i) {
        v[static_cast<std::size_t>(i)].pos[0] = corners[i][0];
        v[static_cast<std::size_t>(i)].pos[1] = corners[i][1];
        v[static_cast<std::size_t>(i)].pos[2] = z;
        v[static_cast<std::size_t>(i)].color[0] = rgba;
        v[static_cast<std::size_t>(i)].color_count = 1;
        v[static_cast<std::size_t>(i)].color_mask = 1;
    }
    const auto clip = gx::transform(s, v);
    const auto tris = gx::assemble(static_cast<std::uint8_t>(gx::Primitive::Quads), clip, gx::cull_mode(s));
    // As GameCube's draw sink: the draw state, then the textures its stages sample.
    auto draw = gx::draw_state(s);
    gx::TextureCache textures(b);
    textures.bind_draw_textures(s, draw);
    b.draw(draw, tris);
}

std::uint32_t pixel(gx::Backend& b, int x, int y) {
    std::vector<std::uint32_t> px(1);
    b.read_color(gx::Rect{x, y, 1, 1}, px);
    return px[0];
}
std::uint32_t depth(gx::Backend& b, int x, int y) {
    std::vector<std::uint32_t> z(1);
    b.read_depth(gx::Rect{x, y, 1, 1}, z);
    return z[0];
}
constexpr gx::Rect kAll{0, 0, kEfbWidth, kEfbHeight};
constexpr std::uint32_t kRed = 0xFF0000FF, kGreen = 0xFF00FF00, kBlue = 0xFFFF0000, kGrey = 0xFF808080;
}  // namespace

TEST_CASE("WARP: adjacent draws batch in order until state changes, readback or clear") {
    auto backend = gx::make_d3d11_backend(true);
    // RGB8 leaves destination alpha untouched.
    backend->clear(kAll, kGrey, 0, true, true, true);
    auto& profile = backend->profile;
    profile.enabled = true;
    auto s = setup();
    quad(*backend, s, -0.5f, kRed);
    quad(*backend, s, -0.5f, kGreen);
    CHECK(profile.submit.calls == 0);
    bp(s, 0x21, (342u + 319u) << 12 | (342u + 527u));
    quad(*backend, s, -0.5f, kBlue);
    CHECK(profile.submit.calls == 1);
    CHECK(pixel(*backend, 100, 100) == kBlue);
    CHECK(pixel(*backend, 500, 100) == kGreen);
    CHECK(profile.submit.calls == 2);
    quad(*backend, s, -0.5f, kRed);
    backend->clear(kAll, kGrey, 0, true, true, true);
    CHECK(pixel(*backend, 100, 100) == kGrey);
    CHECK(profile.submit.calls == 3);
}

TEST_CASE("WARP: depth test keeps the nearer triangle") {
    auto backend = gx::make_d3d11_backend(true);
    backend->clear(kAll, kGrey, 0xFFFFFF, true, true, true);
    gx::State s = setup();
    bp(s, 0x40, 1u | 1u << 1 | 1u << 4);  // test on, Less, update

    // Depth = farZ + zRange * z = (2^24 - 1)(1 + z): z = -0.25 is 0.75 of the range, -0.75 is
    // 0.25 (nearer: smaller). D24 stores round(0.25 * (2^24 - 1)) = round(4194303.75) = 4194304.
    quad(*backend, s, -0.25f, kRed);
    CHECK(pixel(*backend, 320, 264) == kRed);
    quad(*backend, s, -0.75f, kGreen);
    CHECK(pixel(*backend, 320, 264) == kGreen);
    quad(*backend, s, -0.5f, kBlue);  // farther than green: rejected
    CHECK(pixel(*backend, 320, 264) == kGreen);
    CHECK(pixel(*backend, 0, 0) == kGreen);
    CHECK(pixel(*backend, 639, 527) == kGreen);
    CHECK(depth(*backend, 320, 264) == 4194304u);

    SUBCASE("without updates the depth stays") {
        bp(s, 0x40, 1u | 7u << 1);  // test on, Always, no update
        quad(*backend, s, -0.5f, kBlue);
        CHECK(pixel(*backend, 320, 264) == kBlue);
        CHECK(depth(*backend, 320, 264) == 4194304u);
    }
    SUBCASE("with the test off everything draws and nothing is written") {
        bp(s, 0x40, 1u << 4);
        quad(*backend, s, -0.1f, kBlue);
        CHECK(pixel(*backend, 320, 264) == kBlue);
        CHECK(depth(*backend, 320, 264) == 4194304u);
    }
}

TEST_CASE("WARP: a uniform Z texture writes the replacement depth") {
    auto backend = gx::make_d3d11_backend(true);
    backend->clear(kAll, kGrey, 0xFFFFFF, true, true, true);
    std::array<std::uint8_t, 64> rgba8{};
    for (std::size_t at = 0; at < 32; at += 2) {
        rgba8[at] = static_cast<std::uint8_t>(at);  // U24 samples RGB, with varying alpha.
        rgba8[at + 1] = 0xFF;
        rgba8[at + 32] = 0xFF;
        rgba8[at + 33] = 0xFE;
    }
    gx::State s = setup(rgba8);
    bp(s, 0x00, 1);  // one texgen, one TEV stage
    bp(s, 0x28, 0x40);  // sample texture 0
    bp(s, 0x88, 6u << 20 | 3u << 10 | 3u);  // 4x4 RGBA8
    bp(s, 0xF4, 1);
    bp(s, 0xF5, 0xA);  // U24, replace
    bp(s, 0x40, 0x1F);  // always pass and update
    quad(*backend, s, -1.0f, kRed);
    CHECK(pixel(*backend, 320, 264) == kRed);
    CHECK(depth(*backend, 320, 264) == 0xFFFFFF);

    bp(s, 0xF5, 0);
    bp(s, 0x40, 0x13);  // less and update
    quad(*backend, s, -0.25f, kGreen);
    CHECK(pixel(*backend, 320, 264) == kGreen);
    CHECK(depth(*backend, 320, 264) == 0xBFFFFF);
}

TEST_CASE("WARP: an indirect map is bound and read at (0, 0) without texgens") {
    auto backend = gx::make_d3d11_backend(true);
    backend->clear(kAll, kGrey, 0xFFFFFF, true, true, true);
    // An 8x4 I8 texture (one tile) at 0x200: texel (0, 0) is 0x9C, the others 0x11.
    std::vector<std::uint8_t> mem(0x400, 0x11);
    mem[0x200] = 0x9C;
    gx::State s = setup(mem);
    bp(s, 0x00, 1u << 16);                    // no texgens, one TEV stage, one indirect stage
    bp(s, 0x89, 1u << 20 | 3u << 10 | 7u);    // map 1: 8x4 I8
    bp(s, 0x95, 0x200 >> 5);
    bp(s, 0x27, 1);                           // indirect stage 0: map 1, coordinate 0
    bp(s, 0x10, 1u << 7);                     // TEV stage 0: bump alpha from S (alpha), ITF_8
    bp(s, 0x28, 5u << 7);                     // raster channel 5: bump alpha, no texture
    quad(*backend, s, -0.5f, kRed);
    // Dolphin reads indirect stages at fixpoint_uv0 = (0, 0) with no texgens: 0x9C & 248.
    CHECK((pixel(*backend, 320, 264) & 0xFFFFFF) == 0x989898u);
    CHECK((pixel(*backend, 3, 500) & 0xFFFFFF) == 0x989898u);
}

TEST_CASE("WARP: scissor clips") {
    auto backend = gx::make_d3d11_backend(true);
    backend->clear(kAll, kGrey, 0xFFFFFF, true, true, true);
    gx::State s = setup();
    // EFB pixels x 100..199, y 50..149 (inclusive), no offset beyond the SDK's 342.
    bp(s, 0x20, (342u + 100u) << 12 | (342u + 50u));
    bp(s, 0x21, (342u + 199u) << 12 | (342u + 149u));
    quad(*backend, s, -0.5f, kRed);
    CHECK(pixel(*backend, 100, 50) == kRed);
    CHECK(pixel(*backend, 199, 149) == kRed);
    CHECK(pixel(*backend, 150, 100) == kRed);
    CHECK(pixel(*backend, 99, 50) == kGrey);
    CHECK(pixel(*backend, 200, 149) == kGrey);
    CHECK(pixel(*backend, 100, 49) == kGrey);
    CHECK(pixel(*backend, 100, 150) == kGrey);
    CHECK(pixel(*backend, 0, 0) == kGrey);
}

TEST_CASE("WARP: culling drops the back face before the draw") {
    auto backend = gx::make_d3d11_backend(true);
    backend->clear(kAll, kGrey, 0xFFFFFF, true, true, true);
    gx::State s = setup();
    bp(s, 0x00, 1u << 14);  // cull back
    // The quad's corners run clockwise on screen (top-left, top-right, bottom-right): front.
    quad(*backend, s, -0.5f, kRed);
    CHECK(pixel(*backend, 320, 264) == kRed);
    bp(s, 0x00, 2u << 14);  // cull front
    quad(*backend, s, -0.5f, kGreen);
    CHECK(pixel(*backend, 320, 264) == kRed);
}
