#include <doctest/doctest.h>

#include <array>

#include "gc/gx_d3d11/d3d11_backend.hpp"

namespace gx = ezy::gc::gx;

TEST_CASE("WARP: textured quad with clamp, repeat, mirror and linear filtering") {
    auto backend = gx::make_d3d11_backend(true);
    constexpr std::uint32_t red = 0xFF0000FF, green = 0xFF00FF00;
    const std::array<std::uint32_t, 2> texels{red, green};
    gx::DrawState draw;
    draw.textures[3] = backend->texture({}, 2, 1, texels);
    draw.texture_preview = {3, 2, 1, 1};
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
    CHECK(sample(0.375f, gx::TextureWrap::Clamp, true) == 0xFF003FBF);
    gx::TextureKey mipped;
    mipped.levels = 2;
    const std::array<std::uint32_t, 3> levels{red, green, 0xFFFF0000};
    draw.textures[3] = backend->texture(mipped, 2, 1, levels);
    draw.samplers[3].min_lod = draw.samplers[3].max_lod = 16;
    CHECK(sample(0.25f, gx::TextureWrap::Clamp) == levels[2]);
}
