#include <doctest/doctest.h>

#include <array>

#include "gc/gx/gx_state.hpp"
#include "gc/gx/texture_cache.hpp"
#include "gc/gx/texture_decode.hpp"

namespace gx = ezy::gc::gx;
using gx::TextureFormat;

TEST_CASE("GX direct texture formats decode exact colours") {
    std::array<std::uint8_t, 64> tile{};
    tile[0] = 0xA3;
    tile[1] = 0x07;
    CHECK(gx::decode_texture(TextureFormat::I4, 2, 1, tile) == std::vector<std::uint32_t>{0xAAAAAAAA, 0x33333333});
    CHECK(gx::decode_texture(TextureFormat::I8, 1, 1, tile)[0] == 0xA3A3A3A3);
    CHECK(gx::decode_texture(TextureFormat::IA4, 1, 1, tile)[0] == 0xAA333333);
    CHECK(gx::decode_texture(TextureFormat::IA8, 1, 1, tile)[0] == 0xA3070707);
    tile[0] = 0xF8;
    tile[1] = 0x1F;
    CHECK(gx::decode_texture(TextureFormat::RGB565, 1, 1, tile)[0] == 0xFFFF00FF);
    tile[0] = 0x9C;
    tile[1] = 0;
    tile[2] = 0x6F;
    tile[3] = 0x08;
    CHECK(gx::decode_texture(TextureFormat::RGB5A3, 2, 1, tile) == std::vector<std::uint32_t>{0xFF000039, 0xDB8800FF});
    tile[32] = 0x12;
    tile[33] = 0x34;
    CHECK(gx::decode_texture(TextureFormat::RGBA8, 1, 1, tile)[0] == 0x9C341200);
}

TEST_CASE("GX indexed textures and TLUT formats decode exact colours") {
    std::array<std::uint8_t, 32> tile{};
    const std::array<std::uint16_t, 3> entries{0, 0x4080, 0x001F};
    tile[0] = 0x12;
    CHECK(gx::decode_texture(TextureFormat::C4, 1, 1, tile, entries, gx::TlutFormat::IA8)[0] == 0x40808080);
    tile[0] = 1;
    CHECK(gx::decode_texture(TextureFormat::C8, 1, 1, tile, entries, gx::TlutFormat::RGB5A3)[0] == 0x92008800);
    tile[0] = 0xC0;
    tile[1] = 2;
    CHECK(gx::decode_texture(TextureFormat::C14X2, 1, 1, tile, entries, gx::TlutFormat::RGB565)[0] == 0xFFFF0000);
    CHECK_THROWS_AS(gx::decode_texture(TextureFormat::C14X2, 1, 1, tile), gx::GxError);
}

TEST_CASE("GX CMPR uses big-endian selectors and keeps RGB on transparent texels") {
    std::array<std::uint8_t, 32> tile{};
    tile[0] = 0xF8;
    tile[3] = 0x1F;
    tile[4] = 0x1B;  // Selectors 0, 1, 2, 3.
    tile[9] = 0x1F;
    tile[10] = 0xF8;
    tile[12] = 0xE0;
    const auto rgba = gx::decode_texture(TextureFormat::CMPR, 6, 1, tile);
    CHECK(rgba == std::vector<std::uint32_t>{0xFF0000FF, 0xFFFF0000, 0xFF5F009F, 0xFF9F005F, 0x0080007F, 0xFF80007F});
}

TEST_CASE("GX tiled images crop the last tile without changing its stride") {
    std::array<std::uint8_t, 64> tile{};
    tile[32] = 0xFE;
    tile[40] = 0x23;
    const auto rgba = gx::decode_texture(TextureFormat::I8, 9, 2, tile);
    REQUIRE(rgba.size() == 18);
    CHECK(rgba[8] == 0xFEFEFEFE);
    CHECK(rgba[17] == 0x23232323);
    CHECK_THROWS_AS(gx::decode_texture(TextureFormat::I8, 9, 2, std::span(tile).first(63)), gx::GxError);
}

TEST_CASE("a texture rewritten in RAM is decoded again and TLUT loads latch data") {
    std::array<std::uint8_t, 1024> ram{};
    gx::State state(ram);
    gx::NullBackend backend;
    gx::TextureCache cache(backend);
    state.load_bp(0x88100000);  // 1x1 I8
    const auto first = cache.get(state, 0).id;
    CHECK(cache.get(state, 0).id == first);
    ram[0] = 1;
    CHECK(cache.get(state, 0).id != first);
    ram[0] = 0;
    CHECK(cache.get(state, 0).id == first);

    state.load_bp(0x88100C03);  // 4x4 I8
    state.load_bp(0x80000020);  // point mip selection
    state.load_bp(0x84001000);  // through level 1
    const auto mip = cache.get(state, 0).id;
    ram[32] = 0xAB;
    CHECK(cache.get(state, 0).id != mip);
    state.load_bp(0x80000000);
    state.load_bp(0x84000000);

    state.load_bp(0x88800000);  // 1x1 C4
    state.load_bp(0x64000001);  // MEM1 + 32
    state.load_bp(0x65000400);  // One line to TMEM offset 0
    const auto indexed = cache.get(state, 0).id;
    ram[32] = 0xFF;
    CHECK(cache.get(state, 0).id == indexed);
    state.load_bp(0x65000400);
    CHECK(cache.get(state, 0).id != indexed);
}
