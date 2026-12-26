#include <doctest/doctest.h>

#include <array>
#include <filesystem>
#include <vector>

#include "gc/gx_d3d11/d3d11_backend.hpp"
#include "gc/gx_d3d11/png_file.hpp"

namespace gx = ezy::gc::gx;

TEST_CASE("WARP: textured quad with clamp, repeat, mirror and linear filtering") {
    bool enhanced = false;
    SUBCASE("native sampling") {}
    SUBCASE("anisotropic enhancement") { enhanced = true; }
    auto backend = gx::make_d3d11_backend(true, enhanced);
    constexpr std::uint32_t red = 0xFF0000FF, green = 0xFF00FF00;
    const std::array<std::uint32_t, 2> texels{red, green};
    gx::DrawState draw;
    draw.textures[3] = backend->texture({}, 2, 1, texels);
    // One TEV stage that outputs texture map 3 sampled at coordinate 2 (of three texgens):
    // colour d = texture colour, alpha d = texture alpha, a = b = c = zero, clamped. The map is
    // 2 x 1 and the coordinate's scale 2 x 1, so (s, t) / q lands on the map's [0, 1].
    draw.pixel.texgens = 3;
    draw.pixel.stage[0].texture = true;
    draw.pixel.stage[0].texmap = 3;
    draw.pixel.stage[0].texcoord = 2;
    draw.pixel.stage[0].color = 0x08FFF8;
    draw.pixel.stage[0].alpha = 0x08FFC0;
    draw.constants.texdims[3] = {2, 1, 1, 1};
    draw.constants.texdims[2] = {1, 1, 2, 1};
    std::array<gx::ClipVertex, 6> vertices{};
    constexpr float corners[6][2]{{-1, 1}, {1, 1}, {-1, -1}, {-1, -1}, {1, 1}, {1, -1}};
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        vertices[i].pos[0] = corners[i][0];
        vertices[i].pos[1] = corners[i][1];
        vertices[i].pos[3] = 1;
    }
    const auto sample = [&](float u, gx::TextureWrap wrap, bool linear = false) {
        for (auto& vertex : vertices) {
            vertex.tex[2][0] = u * 2;
            vertex.tex[2][1] = 1;
            vertex.tex[2][2] = 2;
        }
        draw.samplers[3].s = wrap;
        draw.samplers[3].mag_linear = draw.samplers[3].min_linear = linear;
        backend->draw(draw, vertices);
        std::array<std::uint32_t, 1> pixel{};
        backend->read_color({1, 1, 1, 1}, pixel);
        return pixel.front();
    };
    CHECK(sample(1.25f, gx::TextureWrap::Clamp) == green);
    CHECK(sample(1.25f, gx::TextureWrap::Repeat) == red);
    CHECK(sample(1.25f, gx::TextureWrap::Mirror) == green);
    // Linear: green weighs 0.25, red 0.75. The TEV rounds the filtered sample, round(255 * s)
    // (Dolphin's sampleTexture): 63.75 -> 64 and 191.25 -> 191.
    CHECK(sample(0.375f, gx::TextureWrap::Clamp, true) == 0xFF0040BF);
    gx::TextureKey mipped;
    mipped.levels = 2;
    const std::array<std::uint32_t, 3> levels{red, green, 0xFFFF0000};
    draw.textures[3] = backend->texture(mipped, 2, 1, levels);
    draw.samplers[3].min_lod = draw.samplers[3].max_lod = 16;
    CHECK(sample(0.25f, gx::TextureWrap::Clamp) == levels[2]);
    CHECK(sample(0.25f, gx::TextureWrap::Clamp, true) == levels[2]);
    draw.samplers[3].min_lod = 0;
    CHECK(sample(0.375f, gx::TextureWrap::Clamp) == red);
    // With zero gradients, magnification still reads the first level.
    CHECK(sample(0.25f, gx::TextureWrap::Clamp, true) == red);
}

TEST_CASE("WARP: a pack's picture of any size is drawn where the texture was") {
    auto backend = gx::make_d3d11_backend(true);
    gx::DrawState draw;
    draw.pixel.texgens = 1;
    draw.pixel.stage[0].texture = true;
    draw.pixel.stage[0].color = 0x08FFF8;
    draw.pixel.stage[0].alpha = 0x08FFC0;
    draw.constants.texdims[0] = {4, 4, 4, 4};  // the console's
    std::array<gx::ClipVertex, 6> vertices{};
    constexpr float corners[6][2]{{-1, 1}, {1, 1}, {-1, -1}, {-1, -1}, {1, 1}, {1, -1}};
    const auto sample = [&](float u) {
        for (std::size_t i = 0; i < vertices.size(); ++i) {
            vertices[i].pos[0] = corners[i][0], vertices[i].pos[1] = corners[i][1], vertices[i].pos[3] = 1;
            vertices[i].tex[0][0] = u, vertices[i].tex[0][1] = 0.1f, vertices[i].tex[0][2] = 1;
        }
        backend->draw(draw, vertices);
        std::array<std::uint32_t, 1> pixel{};
        backend->read_color({1, 1, 1, 1}, pixel);
        return pixel.front();
    };
    gx::PackPicture picture;
    picture.width = 8, picture.height = 4;
    SUBCASE("plain") {
        for (int i = 0; i < 8 * 4; ++i) {
            const bool left = i % 8 < 4;
            for (const int c : {left ? 255 : 0, 0, left ? 0 : 255, 255}) picture.bytes.push_back(static_cast<std::uint8_t>(c));
        }
        SUBCASE("with its smaller levels") { gx::add_levels(picture); }
    }
    SUBCASE("compressed") {
        picture.format = gx::PackPicture::Format::Bc1;
        // A block of red and one of blue, in RGB565.
        picture.bytes = {0x00, 0xF8, 0x00, 0xF8, 0, 0, 0, 0, 0x1F, 0x00, 0x1F, 0x00, 0, 0, 0, 0};
    }
    const auto made = backend->make_pack_texture(picture);
    REQUIRE(made);
    draw.textures[0] = backend->add_pack_texture(made);
    CHECK(sample(0.25f) == 0xFF0000FF);
    CHECK(sample(0.75f) == 0xFFFF0000);
    picture.bytes.resize(3);
    CHECK(backend->make_pack_texture(picture) == nullptr);
    CHECK(backend->pack_budget() >= 64u << 20);
}

TEST_CASE("a .png keeps its colours and transparency") {
    const auto path = std::filesystem::temp_directory_path() / "ezy_png_test.png";
    const std::vector<std::uint32_t> texels{0xFF0000FF, 0x8000FF00, 0x00FF0000, 0x01020304};
    REQUIRE(gx::write_png(path, 2, 2, texels));
    const auto picture = gx::read_png(path);
    std::filesystem::remove(path);
    REQUIRE(picture);
    CHECK(picture->width == 2);
    CHECK(picture->levels == 1);
    REQUIRE(picture->bytes.size() == 16);
    CHECK(std::vector<std::uint8_t>(picture->bytes.begin(), picture->bytes.begin() + 8) == std::vector<std::uint8_t>{255, 0, 0, 255, 0, 255, 0, 128});
    CHECK(std::vector<std::uint8_t>(picture->bytes.begin() + 8, picture->bytes.end()) == std::vector<std::uint8_t>{0, 0, 255, 0, 4, 3, 2, 1});
    CHECK_FALSE(gx::read_png(path));
}
