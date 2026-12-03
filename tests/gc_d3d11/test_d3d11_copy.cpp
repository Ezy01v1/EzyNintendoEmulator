// EFB copies to textures on WARP: draw, copy through the BP registers (gx::efb_copy), then
// draw with the copy as a texture (picked up by the texture cache from MEM1).
#include <doctest/doctest.h>

#include <bit>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/draw_state.hpp"
#include "gc/gx/efb_copy.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/primitives.hpp"
#include "gc/gx/texture_cache.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"

using namespace ezy::gc;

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

// As test_d3d11_draw.cpp: the SDK's EFB viewport and scissor, a pass-through transform, the
// vertex colour through one TEV stage, colour and alpha updates on.
gx::State setup(std::span<const std::uint8_t> mem1) {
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
    bp(s, 0xC0, 0x08FFFA);
    bp(s, 0xC1, 0x08FFD0);
    bp(s, 0xF6, 0u | 1u << 2);
    bp(s, 0xF7, 2u | 3u << 2);
    bp(s, 0xF3, 7u << 16 | 7u << 19);
    bp(s, 0x41, 1u << 3 | 1u << 4);
    return s;
}

void quad(gx::Backend& b, const gx::State& s, float z, std::uint32_t rgba) {
    std::vector<gx::LoadedVertex> v(4);
    const float corners[4][2] = {{-1, 1}, {1, 1}, {1, -1}, {-1, -1}};
    for (std::size_t i = 0; i < 4; ++i) {
        v[i].pos[0] = corners[i][0];
        v[i].pos[1] = corners[i][1];
        v[i].pos[2] = z;
        v[i].color[0] = rgba;
        v[i].color_count = 1;
        v[i].color_mask = 1;
    }
    const auto tris = gx::assemble(static_cast<std::uint8_t>(gx::Primitive::Quads), gx::transform(s, v), gx::cull_mode(s));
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

// An 8x8 copy at (0, 0) to 0x1000, two 32-byte blocks per row, the SDK's copy filter.
void copy_registers(gx::State& s) {
    bp(s, 0x49, 0);
    bp(s, 0x4A, 7u | 7u << 10);
    bp(s, 0x4B, 0x1000 >> 5);
    bp(s, 0x4D, 2);
    bp(s, 0x53, 21u << 12 | 22u << 18);
    bp(s, 0x54, 21);
}
constexpr gx::Rect kAll{0, 0, gx::kEfbWidth, gx::kEfbHeight};
}  // namespace

TEST_CASE("WARP: render, copy to texture, draw with it") {
    auto backend = gx::make_d3d11_backend(true);
    std::vector<std::uint8_t> mem(0x10000, 0xAA);
    gx::State s = setup(mem);
    backend->clear(kAll, 0xFF808080u, 0xFFFFFF, true, true, true);

    // Draw (200, 100, 50), copy it as RGB565 (format field 8): 25 << 11 | 25 << 5 | 6 = 0xCB26.
    quad(*backend, s, -0.5f, 0xFF3264C8u);
    REQUIRE(pixel(*backend, 3, 3) == 0xFF3264C8u);
    copy_registers(s);
    gx::efb_copy(s, *backend, mem, 8u << 3, 0);
    CHECK((mem[0x1000] == 0xCB && mem[0x1001] == 0x26));
    CHECK((mem[0x103E] == 0xCB && mem[0x103F] == 0x26));  // last texel of the second block
    CHECK((mem[0x107E] == 0xCB && mem[0x107F] == 0x26));  // second row of blocks
    CHECK(mem[0x1080] == 0xAA);

    // Clear the EFB, then draw a quad sampling the copy: colour and alpha from texture map 0.
    backend->clear(kAll, 0xFF808080u, 0xFFFFFF, true, true, true);
    bp(s, 0x00, 1);                                    // one texgen, one TEV stage
    bp(s, 0x28, 0x40);                                 // stage 0 samples map 0 with coordinate 0
    bp(s, 0x88, 4u << 20 | 7u << 10 | 7u);             // 8x8 RGB565
    bp(s, 0x94, 0x1000 >> 5);
    bp(s, 0xC0, 0x08FFF8);                             // colour d = texture colour
    bp(s, 0xC1, 0x08FFC0);                             // alpha d = texture alpha
    quad(*backend, s, -0.5f, 0xFF000000u);
    // The RGB565 texture decodes 25 << 3 | 25 >> 2 = 206, 25 << 2 | 25 >> 4 = 101, 6 << 3 | 6 >> 2 = 49.
    CHECK(pixel(*backend, 320, 264) == 0xFF3165CEu);
}

TEST_CASE("WARP: a depth copy reads the depth buffer") {
    auto backend = gx::make_d3d11_backend(true);
    std::vector<std::uint8_t> mem(0x10000, 0xAA);
    gx::State s = setup(mem);
    backend->clear(kAll, 0xFF808080u, 0xFFFFFF, true, true, true);
    bp(s, 0x40, 1u | 7u << 1 | 1u << 4);  // always pass, update
    // z = -0.75: depth round(0.25 * (2^24 - 1)) = 0x400000 (see test_d3d11_draw.cpp).
    quad(*backend, s, -0.75f, 0xFF0000FFu);
    copy_registers(s);
    bp(s, 0x4D, 4);  // RGBA8: two 64-byte blocks per row
    bp(s, 0x43, 3);  // Z24: a depth copy
    gx::efb_copy(s, *backend, mem, 12u << 3, 0);
    // RGBA8 of (0x40, 0x00, 0x00, 0xFF): the a, r pairs, then the g, b pairs.
    CHECK((mem[0x1000] == 0xFF && mem[0x1001] == 0x40));
    CHECK((mem[0x1020] == 0x00 && mem[0x1021] == 0x00));
    CHECK((mem[0x10BE] == 0x00 && mem[0x10BF] == 0x00));
    CHECK(mem[0x1100] == 0xAA);
}
