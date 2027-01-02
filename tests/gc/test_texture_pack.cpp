#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/draw_state.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/texture_cache.hpp"
#include "gc/gx/texture_pack.hpp"
#include "gc/gx/xxh64.hpp"

using namespace ezy::gc::gx;

namespace {

struct Folder {
    std::filesystem::path path = std::filesystem::temp_directory_path() / "ezy_texture_pack_test";
    Folder() {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path / "GTEST1" / "walls");
    }
    ~Folder() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    void write(const std::string& name, const std::vector<std::uint8_t>& bytes) const {
        std::ofstream(path / "GTEST1" / name, std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
};

void put32(std::vector<std::uint8_t>& to, std::size_t at, std::uint32_t value) {
    for (std::size_t i = 0; i < 4; ++i) to[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
}

// `code`: a four-letter one, or empty for 32 bits a texel, blue first.
std::vector<std::uint8_t> dds(std::uint32_t w, std::uint32_t h, std::uint32_t levels, const std::string& code, std::size_t size,
                              std::uint32_t dxgi = 0) {
    std::vector<std::uint8_t> file(128 + (dxgi ? 20 : 0) + size);
    std::copy_n("DDS ", 4, file.begin());
    put32(file, 4, 124), put32(file, 12, h), put32(file, 16, w), put32(file, 28, levels), put32(file, 76, 32);
    if (code.empty()) {
        put32(file, 80, 0x41), put32(file, 88, 32);
        put32(file, 92, 0xFF0000), put32(file, 96, 0xFF00), put32(file, 100, 0xFF), put32(file, 104, 0xFF000000);
    } else {
        put32(file, 80, 4);
        std::copy_n(code.begin(), 4, file.begin() + 84);
    }
    if (dxgi) put32(file, 128, dxgi);
    return file;
}

bool soon(const std::function<bool()>& done) {
    for (int i = 0; i < 2000 && !done(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return done();
}

}  // namespace

TEST_CASE("XXH64 of its known examples") {
    const auto of = [](const std::string& text) {
        return xxh64({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
    };
    CHECK(of("") == 0xEF46DB3751D8E999ull);
    CHECK(of("a") == 0xD24EC4F1A98C6E5Bull);
    CHECK(of("abc") == 0x44BC2CF5AD770999ull);
    CHECK(of("Nobody inspects the spammish repetition") == 0xFBCEA83C8A378BF1ull);
}

TEST_CASE("the name of a texture in a pack") {
    std::vector<std::uint8_t> image(32, 0x35);
    const auto plain = texture_name(TextureFormat::CMPR, 8, 8, true, image, {});
    CHECK(plain.base == "tex1_8x8_m");
    CHECK(plain.texture.size() == 16);
    CHECK(plain.palette.empty());
    CHECK(plain.format == "14");
    CHECK(plain.full() == "tex1_8x8_m_" + plain.texture + "_14");

    // Only the entries from the first to the last one in use count, as they are in the console.
    std::vector<std::uint16_t> palette(16);
    for (std::uint16_t i = 0; i < 16; ++i) palette[i] = static_cast<std::uint16_t>(0x1100 + i);
    const auto name = texture_name(TextureFormat::C4, 8, 8, false, image, palette);
    CHECK(name.format == "8");
    const std::array<std::uint8_t, 6> used{0x11, 3, 0x11, 4, 0x11, 5};
    char hash[20];
    std::snprintf(hash, sizeof hash, "_%016llx", static_cast<unsigned long long>(xxh64(used)));
    CHECK(name.palette == hash);
    palette[6] = palette[2] = 0;
    CHECK(texture_name(TextureFormat::C4, 8, 8, false, image, palette).palette == name.palette);
    palette[4] = 0;
    CHECK(texture_name(TextureFormat::C4, 8, 8, false, image, palette).palette != name.palette);
}

TEST_CASE("pictures in .dds files") {
    auto file = dds(8, 4, 3, "DXT5", 2 * 16 + 16 + 16);
    file[128] = 77;
    auto p = read_dds(file);
    REQUIRE(p);
    CHECK(p->format == PackPicture::Format::Bc3);
    CHECK(p->width == 8);
    CHECK(p->levels == 3);
    CHECK(p->bytes.size() == 64);
    CHECK(p->bytes[0] == 77);
    p = read_dds(dds(8, 8, 1, "DX10", 64, 98));
    REQUIRE(p);
    CHECK(p->format == PackPicture::Format::Bc7);
    file = dds(1, 1, 1, "", 4);
    std::copy_n(std::array<std::uint8_t, 4>{1, 2, 3, 4}.begin(), 4, file.end() - 4);
    p = read_dds(file);
    REQUIRE(p);
    CHECK(p->bytes == std::vector<std::uint8_t>{3, 2, 1, 4});
    CHECK_FALSE(read_dds(dds(8, 8, 1, "DXT1", 31)));       // cut short
    CHECK_FALSE(read_dds(dds(6, 8, 1, "DXT1", 64)));       // not whole blocks
    CHECK_FALSE(read_dds(dds(8, 8, 1, "ATI2", 64)));       // of another kind
    CHECK_FALSE(read_dds(dds(0, 8, 1, "DXT1", 64)));
    CHECK_FALSE(read_dds(std::vector<std::uint8_t>(40)));
}

TEST_CASE("the smaller levels of a picture") {
    PackPicture p;
    p.width = 2, p.height = 2;
    // Two texels seen and two that are not: their colour does not come through.
    p.bytes = {100, 0, 0, 255, 200, 0, 0, 255, 0, 90, 0, 0, 0, 90, 0, 0};
    add_levels(p);
    CHECK(p.levels == 2);
    REQUIRE(p.bytes.size() == 20);
    CHECK(p.bytes[16] == 150);
    CHECK(p.bytes[17] == 0);
    CHECK(p.bytes[19] == 128);
}

TEST_CASE("a texture pack is found, read on demand and kept within its memory") {
    Folder folder;
    const auto block = dds(4, 4, 1, "DXT5", 16);
    folder.write("walls/tex1_4x4_00000000000000aa_14.dds", block);
    folder.write("tex1_8x8_m_00000000000000bb_$_9.DDS", block);
    folder.write("tex1_16x16_$_00000000000000cc_9_arb.dds", block);
    folder.write("tex1_4x4_00000000000000dd_14.dds", {1, 2, 3});
    folder.write("readme.png", block);
    CHECK(TexturePack::folder_of(folder.path, "GTEST1") == folder.path / "GTEST1");
    CHECK(TexturePack::folder_of(folder.path, "GOTHER").empty());
    std::filesystem::create_directories(folder.path / "GOT");
    CHECK(TexturePack::folder_of(folder.path, "GOTHER") == folder.path / "GOT");
    CHECK(TexturePack::open(folder.path / "GOT", {}, {}) == nullptr);
    // As some packs come: a folder of any name, with the game's in a file deep inside.
    std::filesystem::create_directories(folder.path / "Some pack (PNG)" / "Load");
    CHECK(TexturePack::folder_of(folder.path, "RTEST1").empty());
    std::ofstream(folder.path / "Some pack (PNG)" / "Load" / "RTE.txt");
    CHECK(TexturePack::folder_of(folder.path, "RTEST1") == folder.path / "Some pack (PNG)");
    CHECK(TexturePack::folder_of(folder.path, "RTXST1").empty());

    std::atomic<int> alive{0};
    const auto make = [&](const PackPicture& p) -> TexturePack::Made {
        ++alive;
        return {new int(p.width), [&](void* w) {
                    --alive;
                    delete static_cast<int*>(w);
                }};
    };
    auto pack = TexturePack::open(folder.path / "GTEST1", make, {}, 16);
    REQUIRE(pack);
    CHECK(pack->size() == 4);
    const auto wall = pack->find({"tex1_4x4", "00000000000000aa", "", "14"});
    const auto any_palette = pack->find({"tex1_8x8_m", "00000000000000bb", "_0000000000000001", "9"});
    const auto any_texture = pack->find({"tex1_16x16", "0000000000000002", "_00000000000000cc", "9"});
    const auto broken = pack->find({"tex1_4x4", "00000000000000dd", "", "14"});
    for (const auto n : {wall, any_palette, any_texture, broken}) CHECK(n != TexturePack::kNone);
    CHECK(pack->find({"tex1_4x4", "00000000000000ab", "", "14"}) == TexturePack::kNone);
    CHECK(pack->find({"tex1_4x4_m", "00000000000000aa", "", "14"}) == TexturePack::kNone);

    TexturePack::Made first, second, none;
    CHECK(pack->get(wall, first) == TexturePack::State::Waiting);
    CHECK(soon([&] { return pack->get(wall, first) == TexturePack::State::Ready; }));
    CHECK(first != nullptr);
    CHECK(soon([&] { return pack->get(broken, none) == TexturePack::State::Failed; }));
    CHECK(none == nullptr);
    // One more than fits can still be read, but nothing after it while both are drawn.
    CHECK(soon([&] { return pack->get(any_palette, second) == TexturePack::State::Ready; }));
    for (int i = 0; i < 50; ++i) {
        CHECK(pack->get(any_texture, none) == TexturePack::State::Waiting);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(pack->counters().bytes == 32);
    first.reset(), second.reset();
    CHECK(soon([&] { return pack->get(any_texture, none) == TexturePack::State::Ready; }));
    none.reset();
    pack.reset();
    CHECK(alive == 0);
}

TEST_CASE("the game draws with its own texture until the pack's picture comes") {
    struct Recorder final : Backend {
        std::uint32_t next = 0, pack = 0;
        std::vector<std::uint32_t> released;
        void draw(const DrawState&, std::span<const ClipVertex>) override {}
        void clear(Rect, std::uint32_t, std::uint32_t, bool, bool, bool) override {}
        void read_color(Rect, std::span<std::uint32_t>) override {}
        void read_depth(Rect, std::span<std::uint32_t>) override {}
        TextureHandle texture(const TextureKey&, int, int, std::span<const std::uint32_t>) override { return {++next}; }
        void release_texture(TextureHandle t) noexcept override { released.push_back(t.id); }
        std::shared_ptr<void> make_pack_texture(const PackPicture& p) override { return std::make_shared<int>(p.width); }
        TextureHandle add_pack_texture(const std::shared_ptr<void>&) override { return {pack = ++next}; }
    } backend;
    std::array<std::uint8_t, 1024> ram{};
    ram[0] = 9;
    State state(ram);
    state.load_bp(0x88100C03);  // 4x4 I8 (one 8x4 tile)
    state.load_bp(0x80000090);  // linear, without smaller levels
    const auto name = texture_name(TextureFormat::I8, 4, 4, false, std::span(ram).first(32), {});
    Folder folder;
    folder.write(name.full() + ".dds", dds(16, 16, 1, "DXT1", 128));
    auto pack = TexturePack::open(folder.path / "GTEST1", [&](const PackPicture& p) { return backend.make_pack_texture(p); }, {});
    REQUIRE(pack);
    TextureCache cache(backend);
    cache.set_pack(pack.get());
    std::string seen;
    cache.set_seen([&](const TextureName& n, int w, int, std::span<const std::uint32_t> texels) {
        seen = n.full();
        CHECK(w == 4);
        CHECK(texels.size() == 16);
    });
    const auto bind = [&] {
        DrawState draw;
        draw.pixel.stages = 1;
        draw.pixel.stage[0].texture = true;
        cache.bind_draw_textures(state, draw);
        return draw;
    };
    const auto first = bind();
    CHECK(seen == name.full());
    CHECK(first.textures[0].id == 1);
    CHECK(first.samplers[0].max_lod == 0);
    CHECK(soon([&] { return bind().textures[0].id != 1; }));
    const auto then = bind();
    CHECK(then.textures[0].id == backend.pack);
    CHECK(then.samplers[0].mip_linear);
    CHECK(then.samplers[0].max_lod == 255);
    CHECK(backend.released == std::vector<std::uint32_t>{1});
    CHECK(cache.pack_textures() == 1);
    // Another texture at the same place is not in the pack.
    ram[0] = 8;
    CHECK(bind().samplers[0].max_lod == 0);
}
