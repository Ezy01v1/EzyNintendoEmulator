#include <doctest/doctest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "gc/gx_d3d11/d3d11_backend.hpp"
#include "gc/gx_d3d11/shader_cache.hpp"

using namespace ezy::gc;
using gx::d3d11::ShaderCache;

namespace {
struct TempFile {
    std::filesystem::path path;
    explicit TempFile(const char* name) : path(std::filesystem::temp_directory_path() / name) { std::filesystem::remove(path); }
    ~TempFile() { std::error_code e; std::filesystem::remove(path, e); }
};
// A triangle over the whole EFB with a pixel shader that depends on `alpha`.
std::uint32_t draw(gx::Backend& b, std::uint32_t alpha) {
    gx::DrawState state;
    state.pixel.stage[0].alpha = alpha;
    std::array<gx::ClipVertex, 3> v{};
    constexpr float corners[3][2]{{-1, 1}, {3, 1}, {-1, -3}};
    for (std::size_t i = 0; i < 3; ++i) {
        v[i].pos[0] = corners[i][0], v[i].pos[1] = corners[i][1], v[i].pos[3] = 1;
        for (auto& c : v[i].color[0]) c = 0.5f;
    }
    b.draw(state, v);
    std::array<std::uint32_t, 1> px{};
    b.read_color({10, 10, 1, 1}, px);
    return px[0];
}
}  // namespace

TEST_CASE("the shader cache keeps its entries, and drops a damaged tail") {
    TempFile file("ezy_shader_cache_test.bin");
    const std::vector<std::uint8_t> one{1, 2, 3}, two{4, 5, 6, 7};
    const auto a = ShaderCache::key_of("a"), b = ShaderCache::key_of("b"), c = ShaderCache::key_of("c");
    CHECK(a != b);
    {
        ShaderCache cache(file.path);
        CHECK(cache.entries().empty());
        cache.add(a, one);
        cache.add(b, two);
        cache.add(b, one);  // already there
    }
    const auto size = std::filesystem::file_size(file.path);
    SUBCASE("intact") {
        ShaderCache cache(file.path);
        REQUIRE(cache.entries().size() == 2);
        CHECK(cache.entries().at(a) == one);
        CHECK(cache.entries().at(b) == two);
    }
    SUBCASE("cut short") { std::filesystem::resize_file(file.path, size - 1); }
    SUBCASE("a changed byte") {
        std::fstream f(file.path, std::ios::binary | std::ios::in | std::ios::out);
        f.seekp(static_cast<std::streamoff>(size - 2));
        f.put(0x55);
    }
    SUBCASE("another kind of file") {
        std::ofstream(file.path, std::ios::binary) << "something else entirely, longer than a header";
        CHECK(ShaderCache(file.path).entries().empty());
        ShaderCache(file.path).add(a, one);
    }
    // Whatever was lost, new entries go after what is still good.
    ShaderCache(file.path).add(c, two);
    ShaderCache cache(file.path);
    CHECK(cache.entries().at(a) == one);
    CHECK(cache.entries().at(c) == two);
}

TEST_CASE("an unwritable shader cache is not an error") {
    ShaderCache cache(std::filesystem::temp_directory_path());  // a directory
    cache.add(ShaderCache::key_of("a"), std::vector<std::uint8_t>{1});
    CHECK(cache.entries().size() == 1);
}

TEST_CASE("WARP: a second run takes its pixel shaders from the cache") {
    TempFile file("ezy_shader_cache_warp_test.bin");
    std::uint32_t first = 0, second = 0;
    {
        auto b = gx::make_d3d11_backend(true, false, file.path);
        b->profile.enabled = true;
        first = draw(*b, 0x08FFC0);
        second = draw(*b, 0x08FFD0);
        draw(*b, 0x08FFC0);
        CHECK(b->profile.shader.calls == 2);
        CHECK(b->profile.shader_compile.calls == 2);
    }
    {
        auto b = gx::make_d3d11_backend(true, false, file.path);
        b->profile.enabled = true;
        CHECK(draw(*b, 0x08FFC0) == first);
        CHECK(draw(*b, 0x08FFD0) == second);
        CHECK(b->profile.shader_compile.calls == 0);
    }
    // Bytecode that Direct3D refuses is compiled again.
    std::vector<ShaderCache::Key> keys;
    {
        const ShaderCache cache(file.path);
        for (const auto& [key, code] : cache.entries()) keys.push_back(key);
    }
    REQUIRE(keys.size() == 2);
    std::filesystem::remove(file.path);
    for (const auto& key : keys) ShaderCache(file.path).add(key, std::vector<std::uint8_t>(64, 0xCD));
    auto b = gx::make_d3d11_backend(true, false, file.path);
    CHECK(draw(*b, 0x08FFC0) == first);
}
