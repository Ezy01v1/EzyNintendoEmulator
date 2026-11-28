// The Direct3D 11 GX backend, always on WARP (Direct3D's software rasterizer: the same pixels on
// every Windows 10/11 PC).
#include <doctest/doctest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/efb_copy.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"

using namespace ezy::gc;
using gx::kEfbHeight;
using gx::kEfbWidth;

namespace {
std::vector<std::uint32_t> read_all(gx::Backend& b) {
    std::vector<std::uint32_t> px(static_cast<std::size_t>(kEfbWidth * kEfbHeight));
    b.read_color(gx::Rect{0, 0, kEfbWidth, kEfbHeight}, px);
    return px;
}
std::vector<std::uint32_t> read_all_depth(gx::Backend& b) {
    std::vector<std::uint32_t> z(static_cast<std::size_t>(kEfbWidth * kEfbHeight));
    b.read_depth(gx::Rect{0, 0, kEfbWidth, kEfbHeight}, z);
    return z;
}
std::uint32_t at(const std::vector<std::uint32_t>& px, int x, int y) { return px[static_cast<std::size_t>(y * kEfbWidth + x)]; }
unsigned channel(std::uint32_t rgba, int i) { return (rgba >> (8 * i)) & 0xFF; }  // 0 R, 1 G, 2 B, 3 A

gx::ClipVertex vertex(float x, float y, float r, float g, float b) {
    gx::ClipVertex v{};
    v.pos[0] = x, v.pos[1] = y, v.pos[2] = 0.5f, v.pos[3] = 1.0f;
    v.color[0][0] = r, v.color[0][1] = g, v.color[0][2] = b, v.color[0][3] = 1.0f;
    return v;
}
constexpr gx::Rect kAll{0, 0, kEfbWidth, kEfbHeight};
}  // namespace

TEST_CASE("WARP draws a vertex-coloured triangle") {
    auto backend = gx::make_d3d11_backend(true);
    backend->clear(kAll, 0x80402010u, 0, true, true, true);
    // Pixels: red at (0, 0), green at (0, 528), blue at (320, 0): the left half's upper-left
    // triangle. Clip space y grows upward. Pixel (0, 527)'s centre is just outside it.
    const std::vector<gx::ClipVertex> tri = {vertex(-1, 1, 1, 0, 0), vertex(-1, -1, 0, 1, 0), vertex(0, 1, 0, 0, 1)};
    backend->draw(gx::DrawState{}, tri);
    const auto px = read_all(*backend);

    // Near each corner its colour dominates (the pixel centre is half a pixel inside).
    const std::uint32_t red = at(px, 0, 0), green = at(px, 0, 526), blue = at(px, 319, 0);
    CHECK(channel(red, 0) >= 250);
    CHECK(channel(red, 1) <= 3);
    CHECK(channel(red, 2) <= 3);
    CHECK(channel(green, 1) >= 250);
    CHECK(channel(green, 0) <= 3);
    CHECK(channel(green, 2) <= 3);
    CHECK(channel(blue, 2) >= 250);
    CHECK(channel(blue, 0) <= 3);
    CHECK(channel(blue, 1) <= 3);
    CHECK(channel(red, 3) == 255);
    // The middle of the triangle mixes all three.
    const std::uint32_t mid = at(px, 100, 150);
    CHECK(channel(mid, 0) > 20);
    CHECK(channel(mid, 1) > 20);
    CHECK(channel(mid, 2) > 20);
    // Outside the triangle the clear colour is untouched.
    CHECK(at(px, 321, 0) == 0x80402010u);
    CHECK(at(px, 400, 10) == 0x80402010u);
    CHECK(at(px, 639, 527) == 0x80402010u);
    CHECK(at(px, 200, 400) == 0x80402010u);  // below the hypotenuse

    SUBCASE("the scissor limits the draw") {
        backend->clear(kAll, 0x80402010u, 0, true, true, true);
        gx::DrawState state;
        state.scissor = gx::Rect{0, 0, 10, 10};
        backend->draw(state, tri);
        const auto px2 = read_all(*backend);
        CHECK(channel(at(px2, 0, 0), 0) >= 250);
        CHECK(at(px2, 10, 0) == 0x80402010u);
        CHECK(at(px2, 0, 527) == 0x80402010u);
    }
    SUBCASE("a vertex count that is not whole triangles is an error") {
        CHECK_THROWS_AS(backend->draw(gx::DrawState{}, std::span(tri).first(2)), gx::BackendError);
    }
}

TEST_CASE("clear sets color and depth inside the rectangle only") {
    auto backend = gx::make_d3d11_backend(true);
    backend->clear(kAll, 0x11223344u, 0, true, true, true);
    const gx::Rect rect{10, 20, 30, 40};
    backend->clear(rect, 0xAABBCCDDu, 0x123456, true, true, true);
    auto px = read_all(*backend);
    auto z = read_all_depth(*backend);
    CHECK(at(px, 10, 20) == 0xAABBCCDDu);
    CHECK(at(px, 39, 59) == 0xAABBCCDDu);
    CHECK(at(px, 9, 20) == 0x11223344u);
    CHECK(at(px, 40, 20) == 0x11223344u);
    CHECK(at(px, 10, 19) == 0x11223344u);
    CHECK(at(px, 10, 60) == 0x11223344u);
    CHECK(at(z, 10, 20) == 0x123456u);
    CHECK(at(z, 39, 59) == 0x123456u);
    CHECK(at(z, 9, 20) == 0);
    CHECK(at(z, 10, 60) == 0);

    // Every depth value survives the round trip.
    for (const std::uint32_t value : {0x000000u, 0x000001u, 0x7FFFFFu, 0x800000u, 0xABCDEFu, 0xFFFFFEu, 0xFFFFFFu}) {
        backend->clear(gx::Rect{0, 0, 1, 1}, 0, value, false, false, true);
        std::vector<std::uint32_t> one(1);
        backend->read_depth(gx::Rect{0, 0, 1, 1}, one);
        CHECK(one[0] == value);
    }

    // Only the parts asked for change.
    backend->clear(rect, 0x01020304u, 0x654321, true, false, false);  // RGB only
    px = read_all(*backend);
    z = read_all_depth(*backend);
    CHECK(at(px, 20, 30) == 0xAA020304u);
    CHECK(at(z, 20, 30) == 0x123456u);
    backend->clear(rect, 0x55FFFFFFu, 0x654321, false, true, false);  // alpha only
    CHECK(read_all(*backend)[static_cast<std::size_t>(30 * kEfbWidth + 20)] == 0x55020304u);
    backend->clear(rect, 0xFFFFFFFFu, 0x654321, false, false, true);  // depth only
    CHECK(at(read_all(*backend), 20, 30) == 0x55020304u);
    CHECK(at(read_all_depth(*backend), 20, 30) == 0x654321u);

    // A read of part of the EFB returns that part, row by row.
    std::vector<std::uint32_t> part(4);
    backend->read_color(gx::Rect{39, 59, 2, 2}, part);  // the rectangle's last pixel
    CHECK(part == std::vector<std::uint32_t>{0x55020304u, 0x11223344u, 0x11223344u, 0x11223344u});
}

TEST_CASE("a backend failure surfaces as an error") {
    auto backend = gx::make_d3d11_backend(true);
    // 2^24 texels wide. WARP accepts textures past Direct3D 11's documented 16384 (it made
    // 16385 and 2^20 wide ones when tried), but refuses this one with E_INVALIDARG.
    const std::vector<std::uint32_t> texels(1u << 24, 0xFFFFFFFFu);
    try {
        (void)backend->texture(gx::TextureKey{}, 1 << 24, 1, texels);
        FAIL("no error");
    } catch (const gx::BackendError& e) {
        const std::string what = e.what();
        CHECK(what.find("CreateTexture2D") != std::string::npos);
        CHECK(what.find("0x80070057") != std::string::npos);  // E_INVALIDARG
    }
    // A texture the device accepts gets a handle.
    CHECK(backend->texture(gx::TextureKey{}, 2, 2, std::vector<std::uint32_t>(4, 0)).id != 0);
    // Reads must be inside the EFB and match their span.
    std::vector<std::uint32_t> px(4);
    CHECK_THROWS_AS(backend->read_color(gx::Rect{639, 0, 2, 2}, px), gx::BackendError);
    CHECK_THROWS_AS(backend->read_color(gx::Rect{0, 0, 3, 1}, px), gx::BackendError);
}

TEST_CASE("an EFB copy through the D3D11 EFB writes the XFB") {
    auto backend = gx::make_d3d11_backend(true);
    std::vector<std::uint8_t> mem1(0x100000, 0xAA);
    gx::State state(mem1);
    // White clear colour, 8x2 at (0, 0) to 0x8000, stride 32, y scale 1, filter sum 64,
    // colour updates on, RGB8_Z24.
    for (const std::uint32_t w : {0x4F00FFFFu, 0x50FFFFFFu, 0x49000000u, 0x4A000407u, 0x4B000400u, 0x4D000001u,
                                  0x4E000100u, 0x53000000u | 21u << 12 | 22u << 18, 0x54000015u, 0x41000018u,
                                  0x40000000u, 0x43000000u}) {
        state.load_bp(w);
    }
    constexpr std::uint32_t kToXfb = 1u << 14, kClear = 1u << 11;
    // The EFB starts black (Direct3D zero-fills it): the first copy shows black, then clears.
    gx::efb_copy(state, *backend, mem1, kToXfb | kClear, 0);
    const std::vector<std::uint8_t> black = {16, 128, 16, 128}, white = {235, 128, 235, 128};
    for (std::uint32_t i = 0; i < 16; i += 4) CHECK(std::vector<std::uint8_t>(mem1.begin() + 0x8000 + i, mem1.begin() + 0x8004 + i) == black);
    gx::efb_copy(state, *backend, mem1, kToXfb, 0);
    for (std::uint32_t row = 0; row < 2; ++row)
        for (std::uint32_t i = 0; i < 16; i += 4) {
            const std::uint32_t a = 0x8000 + row * 32 + i;
            CHECK(std::vector<std::uint8_t>(mem1.begin() + a, mem1.begin() + a + 4) == white);
        }
    CHECK(mem1[0x8010] == 0xAA);
    CHECK(mem1[0x8040] == 0xAA);
    CHECK(at(read_all(*backend), 8, 0) == 0);  // outside the cleared rectangle
}
