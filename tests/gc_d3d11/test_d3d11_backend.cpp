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
#include "gc/gx_d3d11/hlsl_gen.hpp"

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

    // Exact values. In pixels the triangle is red A (0, 0), green B (0, 528), blue C (320, 0);
    // a pixel is sampled at its centre (x + 0.5, y + 0.5) and, with w = 1, the colour is the
    // linear (barycentric) mix: blue = cx / 320, green = cy / 528, red = 1 - blue - green; each
    // channel is then round(c * 255) (UNORM8), alpha 1 -> 255. Results are 0xAABBGGRR.
    //   (0, 0):     red 0.99749 -> 254, green 0.00095 -> 0, blue 0.00156 -> 0
    //   (0, 526):   red 0.00128 -> 0, green 0.99716 -> 254, blue 0.00156 -> 0
    //   (319, 0):   red 0.00062 -> 0, green 0.00095 -> 0, blue 0.99844 -> 255 (254.60)
    //   (100, 150): red 0.40090 -> 102 (102.23), green 0.28504 -> 73 (72.68), blue 0.31406 -> 80 (80.09)
    CHECK(at(px, 0, 0) == 0xFF0000FEu);
    CHECK(at(px, 0, 526) == 0xFF00FE00u);
    CHECK(at(px, 319, 0) == 0xFFFF0000u);
    CHECK(at(px, 100, 150) == 0xFF504966u);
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
        CHECK(at(px2, 0, 0) == 0xFF0000FEu);
        CHECK(at(px2, 10, 0) == 0x80402010u);
        CHECK(at(px2, 0, 527) == 0x80402010u);
    }
    SUBCASE("a vertex count that is not whole triangles is an error") {
        CHECK_THROWS_AS(backend->draw(gx::DrawState{}, std::span(tri).first(2)), gx::BackendError);
    }
}

TEST_CASE("WARP reuses EFB samples only while the plane, coordinates and content match") {
    auto backend = gx::make_d3d11_backend(true);
    backend->profile.enabled = true;
    const auto& maps = backend->profile.efb_map.calls;
    backend->clear(kAll, 0xFF000000, 42, true, true, true);
    backend->clear({2, 3, 1, 1}, 0xFF001122, 42, true, true, true);
    std::vector<std::uint32_t> region(16), pixel(1);
    backend->read_color({1, 2, 4, 4}, region);
    std::vector<std::uint32_t> scratch(16);
    const auto view = backend->read_texture_pixels({1, 2, 4, 4}, false, scratch);
    REQUIRE(view.size() == region.size());
    CHECK(view.data() != scratch.data());
    CHECK(std::equal(view.begin(), view.end(), region.begin()));
    const auto crop = backend->read_texture_pixels({2, 3, 1, 1}, false, pixel);
    REQUIRE(crop.size() == 1);
    CHECK(crop[0] == 0xFF001122u);
    backend->read_color({2, 3, 1, 1}, pixel);
    CHECK(pixel[0] == 0xFF001122u);
    CHECK(maps == 1);
    backend->read_color({6, 3, 1, 1}, pixel);
    CHECK(pixel[0] == 0xFF000000u);
    CHECK(maps == 2);
    backend->read_depth({6, 3, 1, 1}, pixel);
    CHECK(pixel[0] == 42);
    CHECK(maps == 3);
    backend->clear(kAll, 0, 123, true, true, true);
    CHECK(backend->read_texture_pixels({6, 3, 1, 1}, true, pixel)[0] == 123);
    backend->read_depth({6, 3, 1, 1}, pixel);
    CHECK(pixel[0] == 123);
    CHECK(maps == 4);
    backend->read_color({6, 3, 1, 1}, pixel);
    CHECK(pixel[0] == 0);
    const std::vector<gx::ClipVertex> tri{vertex(-1, 1, 1, 0, 0), vertex(-1, -1, 1, 0, 0), vertex(1, 1, 1, 0, 0)};
    backend->draw(gx::DrawState{}, tri);
    backend->read_color({6, 3, 1, 1}, pixel);
    CHECK(pixel[0] == 0xFF0000FFu);
    CHECK(maps == 6);
    CHECK_THROWS_AS(backend->read_color({6, 3, 1, 1}, region), gx::BackendError);
}

TEST_CASE("WARP predicts read regions, never their contents, and handles unexpected requests") {
    auto b = gx::make_d3d11_backend(true);
    b->profile.enabled = true;
    std::vector<std::uint32_t> pixel(1);
    for (unsigned pass = 0; pass < 3; ++pass) {
        const auto before = b->profile.efb_map.calls;
        b->clear(kAll, 0xFF112233u + pass, 100 + pass, true, true, true);
        b->read_color({8, 4, 1, 1}, pixel);
        CHECK(pixel[0] == 0xFF112233u + pass);
        b->read_depth({2, 7, 1, 1}, pixel);
        CHECK(pixel[0] == 100 + pass);
        b->read_color({3, 6, 1, 1}, pixel);
        CHECK(pixel[0] == 0xFF112233u + pass);
        CHECK(b->profile.efb_map.calls - before == (pass ? 2 : 3));
        if (pass == 2) {
            b->read_color({500, 160, 1, 1}, pixel);
            CHECK(pixel[0] == 0xFF112235u);
            CHECK(b->profile.efb_map.calls - before == 3);
        }
    }
}

TEST_CASE("WARP vertex uploads append, wrap and survive a clear between draws") {
    auto backend = gx::make_d3d11_backend(true);
    gx::DrawState state;
    state.scissor = gx::Rect{0, 0, 2, 2};
    for (int i = 0; i < 4000; ++i) {
        const float red = (i & 1) ? 1.0f : 0.0f;
        const std::vector<gx::ClipVertex> tri{vertex(-1, 1, red, 0, 0), vertex(-1, -1, red, 0, 0),
                                              vertex(1, 1, red, 0, 0)};
        if (i == 3999) backend->clear(kAll, 0xFFFFFFFFu, 0, true, true, true);
        backend->draw(state, tri);
    }
    const auto px = read_all(*backend);
    CHECK(at(px, 0, 0) == 0xFF0000FFu);
    CHECK(at(px, 2, 2) == 0xFFFFFFFFu);
}

TEST_CASE("a fetched pixel is the one there when it was asked for") {
    auto backend = gx::make_d3d11_backend(true);
    gx::DrawState state;
    const std::vector<gx::ClipVertex> tri{vertex(-1, 1, 1, 0, 0), vertex(-0.99f, 1, 1, 0, 0), vertex(-1, 0.99f, 1, 0, 0)};
    std::array<std::shared_ptr<std::atomic<std::uint64_t>>, 6> got;
    for (unsigned i = 0; i < got.size(); ++i) {
        got[i] = std::make_shared<std::atomic<std::uint64_t>>(0);
        backend->clear(kAll, 0x11223300u + i, 0x123400 + i, true, true, true);
        REQUIRE(backend->fetch_pixel(200 + static_cast<int>(i), 527, i % 2 != 0, got[i]));
    }
    CHECK_FALSE(backend->fetch_pixel(640, 0, true, got[0]));
    const auto ready = [&] {
        return std::ranges::all_of(got, [](const auto& g) { return (g->load() & gx::Backend::kPixelReady) != 0; });
    };
    // They arrive while drawing goes on.
    for (int i = 0; i < 100000 && !ready(); ++i) {
        backend->draw(state, tri);
        backend->clear({0, 0, 1, 1}, 0, 0, true, true, true);
    }
    REQUIRE(ready());
    for (unsigned i = 0; i < got.size(); ++i)
        CHECK(static_cast<std::uint32_t>(got[i]->load()) == (i % 2 ? 0x123400 + i : 0x11223300u + i));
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
    // Reject oversize textures before walking the mip levels or allocating a GPU resource.
    try {
        (void)backend->texture(gx::TextureKey{}, 1 << 24, 1, {});
        FAIL("no error");
    } catch (const gx::BackendError& e) {
        CHECK(std::string(e.what()).find("invalid dimensions") != std::string::npos);
    }
    gx::TextureKey mipped;
    mipped.levels = 2;
    CHECK_THROWS_AS(backend->texture(mipped, 2, 2, std::vector<std::uint32_t>(4, 0)), gx::BackendError);
    // A texture the device accepts gets a handle.
    CHECK(backend->texture(gx::TextureKey{}, 2, 2, std::vector<std::uint32_t>(4, 0)).id != 0);
    // Reads must be inside the EFB and match their span.
    std::vector<std::uint32_t> px(4);
    CHECK_THROWS_AS(backend->read_color(gx::Rect{639, 0, 2, 2}, px), gx::BackendError);
    CHECK_THROWS_AS(backend->read_color(gx::Rect{0, 0, 3, 1}, px), gx::BackendError);
}

TEST_CASE("a failed Direct3D call names the call, the HRESULT and a removed device's reason") {
    // Any failure: the call and the HRESULT in hex.
    CHECK(gx::d3d11_error_message("Map (vertices)", static_cast<long>(0x80070057), 0) ==
          "Direct3D 11: Map (vertices) failed with HRESULT 0x80070057");
    // DXGI_ERROR_DEVICE_REMOVED and DXGI_ERROR_DEVICE_RESET also give GetDeviceRemovedReason
    // (here DXGI_ERROR_DEVICE_HUNG).
    CHECK(gx::d3d11_error_message("Draw", static_cast<long>(0x887A0005), static_cast<long>(0x887A0006)) ==
          "Direct3D 11: Draw failed with HRESULT 0x887A0005 (the device was removed, reason 0x887A0006)");
    CHECK(gx::d3d11_error_message("Draw", static_cast<long>(0x887A0007), static_cast<long>(0x887A0007)) ==
          "Direct3D 11: Draw failed with HRESULT 0x887A0007 (the device was removed, reason 0x887A0007)");
}

TEST_CASE("a pixel shader that does not compile throws BackendError with the compiler's message") {
    try {
        (void)gx::d3d11::compile_pixel_shader("not hlsl");
        FAIL("no error");
    } catch (const gx::BackendError& e) {
        const std::string what = e.what();
        CHECK(what.find("D3DCompile (GX pixel shader) failed with HRESULT 0x") != std::string::npos);
        CHECK(what.find("error X") != std::string::npos);  // the compiler's own message
    }
}

TEST_CASE("WARP packed XFB matches the CPU including padding, scaling and gamma") {
    auto backend = gx::make_d3d11_backend(true);
    backend->clear(kAll, 0xFF80E100u, 0, true, true, true);
    const std::vector<gx::ClipVertex> tri{vertex(-1, 1, 1, 0, 0), vertex(-1, -1, 0, 1, 0), vertex(1, 1, 0, 0, 1)};
    backend->draw(gx::DrawState{}, tri);
    for (const auto rect : {gx::Rect{3, 7, 602, 451}, gx::Rect{638, 527, 2, 1}, kAll}) {
        std::vector<std::uint32_t> pixels(static_cast<std::size_t>(rect.width * rect.height));
        backend->read_color(rect, pixels);
        const auto stride = static_cast<std::uint32_t>(2 * rect.width + 12);
        for (float scale : {1.0f, 1.2f, 0.75f}) {
            const float gamma = scale == 1.0f ? 1.0f : 2.2f;
            const auto sum = scale == 1.0f ? 64u : 137u;
            std::vector<std::uint8_t> expected(stride * gx::xfb_copy_rows(rect.height, scale), 0xAB);
            auto actual = expected;
            gx::write_xfb_copy(expected, 0, stride, rect, scale, pixels, gamma, sum);
            REQUIRE(backend->read_xfb(rect, actual, stride, scale, gamma, sum));
            CHECK(actual == expected);
        }
    }
    CHECK(at(read_all(*backend), 639, 527) == 0xFF80E100u);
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
