// EFB copies that stay on the GPU: the same texels, textures and MEM1 bytes as the CPU path.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <random>
#include <span>
#include <cstring>
#include <thread>
#include <vector>

#include "gc/guest_ram.hpp"
#include "gc/gx/deferred_copies.hpp"
#include "gc/gx/efb_copy.hpp"
#include "gc/gx/efb_encode.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/texture_cache.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"
#include "gc/vi.hpp"

using namespace ezy::gc;
using gx::EfbCopyFormat;
using gx::TextureFormat;

namespace {
constexpr gx::Rect kAll{0, 0, gx::kEfbWidth, gx::kEfbHeight};

// Different colours and depths everywhere, on both sides of every edge the copies below use.
void fill_efb(gx::Backend& b, unsigned seed) {
    std::mt19937 rng(seed);
    b.clear(kAll, rng(), rng() & 0xFFFFFF, true, true, true);
    std::vector<std::uint32_t> noise(256 * 256);
    for (auto& texel : noise) texel = rng();
    gx::DrawState draw;
    draw.textures[0] = b.texture({}, 256, 256, noise);
    draw.pixel.texgens = 1;
    draw.pixel.stage[0].texture = true;
    draw.pixel.stage[0].color = 0x08FFF8;
    draw.pixel.stage[0].alpha = 0x08FFC0;
    draw.constants.texdims[0] = {256, 256, 256, 256};
    draw.samplers[0].s = draw.samplers[0].t = gx::TextureWrap::Repeat;
    draw.depth = {true, gx::CompareFunc::Always, true};
    // The depth varies over the screen, up to 1.
    constexpr float corners[6][2]{{-1, 1}, {1, 1}, {-1, -1}, {-1, -1}, {1, 1}, {1, -1}};
    std::array<gx::ClipVertex, 6> v{};
    for (std::size_t i = 0; i < v.size(); ++i) {
        const float x = corners[i][0], y = corners[i][1];
        v[i].pos[0] = x, v[i].pos[1] = y, v[i].pos[2] = 0.5f + 0.3f * x - 0.2f * y, v[i].pos[3] = 1;
        v[i].tex[0][0] = (x + 1) / 2 * 640 / 256, v[i].tex[0][1] = (1 - y) / 2 * 528 / 256, v[i].tex[0][2] = 1;
    }
    b.draw(draw, v);
    for (int i = 0; i < 40; ++i) {
        const int x = static_cast<int>(rng() % 600), y = static_cast<int>(rng() % 500);
        b.clear({x, y, 1 + static_cast<int>(rng() % 40), 1 + static_cast<int>(rng() % 28)}, rng(), rng() & 0xFFFFFF, true, true, true);
    }
}

std::vector<std::uint32_t> cpu_texels(gx::Backend& b, const gx::TextureCopy& copy, gx::Rect src) {
    const auto area = gx::texture_copy_area(copy, src);
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(area.width * area.height));
    if (copy.efb_format == 3) b.read_depth(area, pixels);
    else b.read_color(area, pixels);
    return gx::sample_texture_copy(copy, src, area, pixels);
}

// Every filter, format, scale and clamp the copy registers can ask for.
void compare_texels(gx::Backend& b) {
    std::vector<gx::Rect> rects{{0, 0, 608, 448}, {204, 164, 200, 120}, {637, 525, 3, 3}, {11, 501, 90, 27}, {0, 0, 2, 2}};
    for (std::uint32_t format = 0; format < 4; ++format) {
        for (unsigned bits = 0; bits < 16; ++bits) {
            gx::TextureCopy copy;
            copy.format = bits & 1 ? EfbCopyFormat::RGBA8 : EfbCopyFormat::R4;  // 4x4 or 8x8 padding
            copy.efb_format = format;
            copy.half = (bits & 2) != 0;
            copy.clamp_top = copy.clamp_bottom = (bits & 4) != 0;
            copy.intensity = (bits & 8) != 0;
            if (bits & 4) copy.filter = {16, 32, 16};
            if (bits & 8) copy.filter = {126, 189, 126}, copy.gamma = 2.2f;
            for (const auto& src : rects) {
                const auto expected = cpu_texels(b, copy, src);
                if (expected.empty()) continue;
                const auto ticket = b.begin_texture_copy(copy, src);
                REQUIRE(ticket != 0);
                std::vector<std::uint32_t> actual(expected.size());
                b.read_copy(ticket, actual);
                b.release_copy(ticket);
                CAPTURE(format);
                CAPTURE(bits);
                CAPTURE(src.x);
                CHECK((actual == expected));
            }
        }
    }
}

// Draws `texture` one texel per pixel and reads it back.
std::vector<std::uint32_t> show(gx::Backend& b, gx::TextureHandle texture, int w, int h, unsigned level = 0) {
    gx::DrawState draw;
    draw.samplers[0].min_lod = draw.samplers[0].max_lod = 16 * level;
    w >>= level, h >>= level;
    draw.textures[0] = texture;
    draw.pixel.texgens = 1;
    draw.pixel.stage[0].texture = true;
    draw.pixel.stage[0].color = 0x08FFF8;
    draw.pixel.stage[0].alpha = 0x08FFC0;
    const auto fw = static_cast<float>(w), fh = static_cast<float>(h);
    draw.constants.texdims[0] = {w, h, w, h};
    draw.viewport.width = fw, draw.viewport.height = fh;
    constexpr float corners[6][2]{{-1, 1}, {1, 1}, {-1, -1}, {-1, -1}, {1, 1}, {1, -1}};
    std::array<gx::ClipVertex, 6> v{};
    for (std::size_t i = 0; i < v.size(); ++i) {
        v[i].pos[0] = corners[i][0], v[i].pos[1] = corners[i][1], v[i].pos[3] = 1;
        v[i].tex[0][0] = (corners[i][0] + 1) / 2, v[i].tex[0][1] = (1 - corners[i][1]) / 2, v[i].tex[0][2] = 1;
    }
    b.draw(draw, v);
    std::vector<std::uint32_t> out(static_cast<std::size_t>(w * h));
    b.read_color({0, 0, w, h}, out);
    return out;
}

void compare_textures(gx::Backend& b) {
    using C = EfbCopyFormat;
    using T = TextureFormat;
    const std::vector<std::pair<C, std::vector<T>>> cases{
        {C::R4, {T::I4}}, {C::R8_0x1, {T::I8}}, {C::RA4, {T::IA4, T::I8}}, {C::RA8, {T::IA8, T::RGB565}},
        {C::RGB565, {T::RGB565, T::RGB5A3}}, {C::RGB5A3, {T::RGB5A3, T::IA8}}, {C::RGBA8, {T::RGBA8}}, {C::A8, {T::I8}},
        {C::R8, {T::I8, T::IA4}}, {C::G8, {T::I8}}, {C::B8, {T::I8}}, {C::RG8, {T::IA8, T::RGB5A3}}, {C::GB8, {T::IA8}}};
    unsigned seed = 100;
    for (const auto& [format, textures] : cases) {
        for (const auto texture : textures) {
            fill_efb(b, seed++);
            gx::TextureCopy copy;
            copy.format = format;
            copy.efb_format = 1;  // RGBA6: every channel, alpha included, varies
            const gx::Rect src{33, 40, 64, 48};
            const auto texels = cpu_texels(b, copy, src);
            std::vector<std::uint8_t> bytes(gx::texture_size(texture, 64, 48));
            gx::encode_efb_copy(format, texels, 64, 48, bytes, 0, static_cast<std::uint32_t>(bytes.size() / (texture == T::I4 ? 6 : 12)));
            const auto decoded = gx::decode_texture(texture, 61, 47, bytes);
            const auto ticket = b.begin_texture_copy(copy, src);
            const auto gpu = b.copy_texture(ticket, format, texture, 61, 47);
            REQUIRE(gpu.id != 0);
            CAPTURE(static_cast<int>(format));
            CAPTURE(static_cast<int>(texture));
            CHECK((show(b, gpu, 61, 47) == show(b, b.texture({}, 61, 47, decoded), 61, 47)));
            b.release_copy(ticket);
        }
    }
}

void compare_xfb(gx::Backend& b) {
    for (const auto src : {gx::Rect{0, 0, 608, 448}, gx::Rect{3, 7, 602, 451}}) {
        std::vector<std::uint8_t> expected(static_cast<std::size_t>(src.width * 2 * src.height));
        REQUIRE(b.read_xfb(src, expected, static_cast<std::uint32_t>(src.width * 2), 1.0f, 1.7f, 64));
        std::vector<std::uint32_t> actual(expected.size() / 4);
        const auto ticket = b.begin_xfb_copy(src, 1.7f, 64);
        REQUIRE(ticket != 0);
        b.clear(kAll, 0, 0, true, true, true);  // the copy is of the EFB before this
        b.read_copy(ticket, actual);
        CHECK(std::ranges::equal(std::as_bytes(std::span(actual)), std::as_bytes(std::span(expected))));
        b.release_copy(ticket);
        fill_efb(b, 7);
    }
}

// The same copy commands on two machines: one synchronous, one deferred.
struct Pair {
    std::unique_ptr<gx::Backend> sync = gx::make_d3d11_backend(true), async = gx::make_d3d11_backend(true);
    std::vector<std::uint8_t> a = std::vector<std::uint8_t>(0x200000, 0xAA), b = a;
    gx::State sa{a}, sb{b};
    gx::DeferredCopies deferred{*async, b};

    Pair() {
        fill(1);
        bp(0x53, 21u << 12 | 22u << 18);
        bp(0x54, 21);
        bp(0x4E, 256);
    }
    void fill(unsigned seed) { fill_efb(*sync, seed), fill_efb(*async, seed); }
    void bp(std::uint8_t reg, std::uint32_t value) {
        sa.load_bp(std::uint32_t{reg} << 24 | value);
        sb.load_bp(std::uint32_t{reg} << 24 | value);
    }
    void copy(std::uint32_t dest, gx::Rect r, std::uint32_t stride, std::uint32_t command) {
        bp(0x49, static_cast<std::uint32_t>(r.x | r.y << 10));
        bp(0x4A, static_cast<std::uint32_t>((r.width - 1) | (r.height - 1) << 10));
        bp(0x4B, dest >> 5);
        bp(0x4D, stride >> 5);
        gx::efb_copy(sa, *sync, a, command, 0);
        gx::efb_copy(sb, *async, b, command, 0, {}, &deferred);
    }
    const gx::DeferredCopies::Counters& n() const { return deferred.counters(); }
};
constexpr std::uint32_t kRgb565 = 8u << 3, kXfb = 1u << 14;
}  // namespace

TEST_CASE("WARP deferred copies hold the texels of the CPU copy") {
    auto b = gx::make_d3d11_backend(true);
    fill_efb(*b, 1);
    compare_texels(*b);
    compare_xfb(*b);
}
TEST_CASE("WARP deferred copies decode to the texture MEM1 would give") {
    auto b = gx::make_d3d11_backend(true);
    compare_textures(*b);
}
// Run by hand (--no-skip): depends on this computer's GPU.
TEST_CASE("hardware deferred copies match the CPU" * doctest::skip()) {
    auto b = gx::make_d3d11_backend(false);
    for (unsigned seed = 1; seed < 6; ++seed) {
        fill_efb(*b, seed);
        compare_texels(*b);
    }
    compare_xfb(*b);
    compare_textures(*b);
}

TEST_CASE("a deferred copy reaches MEM1 on the first access") {
    if (!gx::DeferredCopies::available()) return;
    Pair p;
    p.copy(0x20060, {204, 164, 200, 120}, 1600, kRgb565);
    CHECK(p.n().deferred == 1);
    CHECK(p.n().resolved == 0);
    SUBCASE("a read") {
        CHECK(static_cast<volatile std::uint8_t&>(p.b[0x21000]) == p.a[0x21000]);
        CHECK(p.n().resolved == 1);
    }
    SUBCASE("a write keeps the rest of the copy") {
        p.a[0x21001] = p.b[0x21001] = 0x5C;
    }
    SUBCASE("the EFB changes first") {
        p.fill(9);
    }
    p.deferred.resolve_all();
    CHECK((p.a == p.b));
}

TEST_CASE("data beside a deferred copy smaller than a page") {
    if (!gx::DeferredCopies::available()) return;
    Pair p;
    p.copy(0x40060, {8, 40, 2, 2}, 64, 12u << 3);
    SUBCASE("data beside it on the same page leaves it pending") {
        p.a[0x40010] = 0x77;
        auto& beside = static_cast<volatile std::uint8_t&>(p.b[0x40010]);
        beside = 0x77;
        CHECK(beside == 0x77);
        CHECK(p.n().stepped == 2);
        CHECK(p.n().resolved == 0);
        // The last byte before it, and an access that reaches it.
        CHECK(static_cast<volatile std::uint8_t&>(p.b[0x4005F]) == 0xAA);
        CHECK(p.n().resolved == 0);
        CHECK(reinterpret_cast<volatile std::uint32_t&>(p.b[0x4005E]) != 0);
        CHECK(p.n().resolved == 1);
    }
    SUBCASE("busy data beside it resolves the copy") {
        for (int i = 0; i < 300; ++i) CHECK(static_cast<volatile std::uint8_t&>(p.b[0x40010]) == 0xAA);
        CHECK(p.n().stepped == 250);
        CHECK(p.n().resolved == 1);
    }
    CHECK((p.a == p.b));
}

TEST_CASE("deferred copies with a second view of MEM1") {
    if (!gx::DeferredCopies::available()) return;
    constexpr std::size_t kSize = 0x200000;
    GuestRam ram(kSize);
    REQUIRE(!ram.alias().empty());
    const auto sync = gx::make_d3d11_backend(true), async = gx::make_d3d11_backend(true);
    std::vector<std::uint8_t> expected(kSize);
    std::mt19937 random(4);
    for (auto& byte : expected) byte = static_cast<std::uint8_t>(random());
    std::ranges::copy(expected, ram.data());
    gx::State sa{expected}, sb{ram.alias()};
    gx::DeferredCopies deferred{*async, ram.bytes(), ram.alias()};
    const auto bp = [&](std::uint8_t reg, std::uint32_t value) {
        sa.load_bp(std::uint32_t{reg} << 24 | value);
        sb.load_bp(std::uint32_t{reg} << 24 | value);
    };
    bp(0x53, 21u << 12 | 22u << 18);
    bp(0x54, 21);
    bp(0x4E, 256);
    const auto copy = [&](std::uint32_t dest, gx::Rect r, std::uint32_t stride, std::uint32_t command) {
        bp(0x49, static_cast<std::uint32_t>(r.x | r.y << 10));
        bp(0x4A, static_cast<std::uint32_t>((r.width - 1) | (r.height - 1) << 10));
        bp(0x4B, dest >> 5);
        bp(0x4D, stride >> 5);
        gx::efb_copy(sa, *sync, expected, command, 0);
        gx::efb_copy(sb, *async, ram.bytes(), command, 0, {}, &deferred);
    };
    fill_efb(*sync, 5), fill_efb(*async, 5);
    copy(0x40060, {8, 40, 2, 2}, 64, 12u << 3);
    // Loads and stores beside it run without opening the page.
    const auto check = [&]<typename T>(std::uint32_t at, T value) {
        T was;
        std::memcpy(&was, &expected[at], sizeof(T));
        CHECK(reinterpret_cast<volatile T&>(ram.bytes()[at]) == was);
        std::memcpy(&expected[at], &value, sizeof(T));
        reinterpret_cast<volatile T&>(ram.bytes()[at]) = value;
        CHECK(reinterpret_cast<volatile T&>(ram.bytes()[at]) == value);
    };
    check(0x40010u, std::uint8_t{0x91});
    check(0x40014u, std::uint16_t{0x8123});
    check(0x40018u, 0x89ABCDEFu);
    check(0x40020u, 0xFEDCBA9876543210u);
    check(0x40058u, 0x1122334455667788u);
    CHECK(deferred.counters().by_hand > 10);
    CHECK(deferred.counters().resolved == 0);
    CHECK(static_cast<volatile std::uint8_t&>(ram.bytes()[0x40060]) == expected[0x40060]);
    CHECK(deferred.counters().resolved == 1);
    CHECK(std::ranges::equal(ram.bytes(), expected));

    // Another thread asks for the copies while this one uses the same pages.
    for (int round = 0; round < 60; ++round) {
        fill_efb(*sync, static_cast<unsigned>(round)), fill_efb(*async, static_cast<unsigned>(round));
        copy(0x50040, {0, 0, 2, 2}, 64, 12u << 3);
        copy(0x60060, {204, 164, 200, 120}, 1600, kRgb565);
        const auto before = expected;
        std::thread other([&] {
            deferred.prepare_access(0x50040, 4);
            deferred.prepare_access(0x60060 + 64 * 1600 / 4, 4);
        });
        bool same = true;
        for (std::uint32_t i = 0; i < 400; ++i) {
            const auto at = i & 1 ? 0x50000u + random() % 0x1000 : 0x60000u + random() % 0xC000;
            same = same && static_cast<volatile std::uint8_t&>(ram.bytes()[at]) == before[at];
            // Beside the copies, also on their pages.
            const auto own = 0x50800u + random() % 0x800;
            expected[own] = static_cast<std::uint8_t>(i);
            static_cast<volatile std::uint8_t&>(ram.bytes()[own]) = static_cast<std::uint8_t>(i);
            if (at == own || (at >= 0x50800 && at < 0x51000)) same = true;
        }
        other.join();
        CHECK(same);
        deferred.resolve_all();
        REQUIRE(std::ranges::equal(ram.bytes(), expected));
    }
}

// Spider-Man 2 keeps small copies beside data that it uses all the time.
TEST_CASE("small copies on a page that the guest never leaves alone") {
    if (!gx::DeferredCopies::available()) return;
    constexpr std::size_t kSize = 0x100000;
    GuestRam ram(kSize);
    REQUIRE(!ram.alias().empty());
    const auto sync = gx::make_d3d11_backend(true), async = gx::make_d3d11_backend(true);
    std::vector<std::uint8_t> expected(kSize, 0xAA);
    std::ranges::copy(expected, ram.data());
    gx::State sa{expected}, sb{ram.alias()};
    gx::DeferredCopies deferred{*async, ram.bytes(), ram.alias()};
    constexpr std::uint32_t kAt = 0x40060, kBytes = 0x800;
    const auto copy = [&](unsigned seed) {
        fill_efb(*sync, seed), fill_efb(*async, seed);
        for (auto* state : {&sa, &sb}) {
            const auto bp = [&](std::uint8_t reg, std::uint32_t value) { state->load_bp(std::uint32_t{reg} << 24 | value); };
            bp(0x53, 21u << 12 | 22u << 18), bp(0x54, 21), bp(0x4E, 256);
            bp(0x49, 8 | 40 << 10), bp(0x4A, 31 | 31 << 10), bp(0x4B, kAt >> 5), bp(0x4D, 256 >> 5);
        }
        gx::efb_copy(sa, *sync, expected, kRgb565, 0);
        gx::efb_copy(sb, *async, ram.bytes(), kRgb565, 0, {}, &deferred);
    };
    const auto at = [&](std::uint32_t address) -> volatile std::uint8_t& { return ram.bytes()[address]; };
    const auto use_page = [&] {
        for (std::uint32_t i = 0; i < 600; ++i) {
            const auto beside = i & 1 ? 0x40000 + i % 0x60 : kAt + kBytes + i;
            expected[beside] = static_cast<std::uint8_t>(i);
            at(beside) = static_cast<std::uint8_t>(i);
        }
    };
    const auto& n = deferred.counters();
    SUBCASE("they stop being protected") {
        for (unsigned round = 0; round < 12; ++round) copy(round), use_page();
        const auto faults = n.faults, resolved = n.resolved;
        copy(20);
        use_page();
        CHECK(n.faults == faults);
        CHECK(n.resolved == resolved);  // nobody waited for the GPU
        // A draw takes it from the GPU.
        const auto texture = deferred.texture(kAt, TextureFormat::RGB565, 32, 32);
        CHECK(texture.id != 0);
        SUBCASE("whoever has to be exact is") {
            deferred.prepare_access(kAt + 0x100, 4);
            CHECK(std::ranges::equal(ram.bytes(), expected));
        }
        SUBCASE("the bytes come by themselves") {
            for (int i = 0; i < gx::DeferredCopies::kEdgeFields; ++i) deferred.end_field();
            CHECK(std::ranges::equal(ram.bytes(), expected));
        }
        SUBCASE("what the guest writes there is newer") {
            expected[kAt + 0x123] ^= 0xFF;
            const auto value = at(kAt + 0x123) = expected[kAt + 0x123];
            // The bytes of this copy have not come: tell the two apart.
            CHECK(value == expected[kAt + 0x123]);
            CHECK(deferred.texture(kAt, TextureFormat::RGB565, 32, 32).id == 0);
            // And so may be the bytes that it left with the value they had: nothing comes on them.
            const std::vector<std::uint8_t> guests(ram.bytes().begin() + kAt, ram.bytes().begin() + kAt + 0x800);
            std::ranges::copy(guests, expected.begin() + kAt);
        }
    }
    SUBCASE("unless the guest reads them") {
        for (unsigned round = 0; round < 12; ++round) {
            copy(round);
            CHECK(at(kAt + 0x40) == expected[kAt + 0x40]);
            use_page();
            copy(round + 50);
            use_page();
        }
        const auto resolved = n.resolved;
        copy(20);
        CHECK(at(kAt + 0x7F0) == expected[kAt + 0x7F0]);
        CHECK(n.resolved == resolved + 1);
    }
    SUBCASE("or also then, if they may come late") {
        deferred.allow_late(true);
        for (unsigned round = 0; round < 16; ++round) {
            copy(round);
            for (std::uint32_t i = 0; i < 20; ++i) (void)at(0x40000 + i);
            (void)at(kAt + 0x40);
        }
        const auto faults = n.faults;
        copy(20);
        use_page();
        CHECK(n.faults == faults);
        for (int i = 0; i < gx::DeferredCopies::kEdgeFields; ++i) deferred.end_field();
        CHECK(std::ranges::equal(ram.bytes(), expected));
    }
    deferred.resolve_all();
    CHECK(std::ranges::equal(ram.bytes(), expected));
}

TEST_CASE("the shared pages at the edges of a deferred copy") {
    if (!gx::DeferredCopies::available()) return;
    Pair p;
    // The vector's own offset in its page decides where the edges are.
    const auto page = reinterpret_cast<std::uintptr_t>(p.b.data() + 0x20060) & 4095;
    REQUIRE(page != 0);
    p.copy(0x20060, {204, 164, 200, 120}, 1600, kRgb565);
    auto& first = static_cast<volatile std::uint8_t&>(p.b[0x20060]);
    SUBCASE("beside them nothing faults") {
        p.a[0x20050] = 0x11;
        static_cast<volatile std::uint8_t&>(p.b[0x20050]) = 0x11;
        CHECK(p.n().faults == 0);
    }
    const auto end_fields = [&](int n) {
        for (; n > 0; --n) p.deferred.end_field();
    };
    constexpr int kFields = gx::DeferredCopies::kEdgeFields;
    SUBCASE("written after a few fields, once") {
        end_fields(kFields - 1);
        CHECK(first == 0xAA);
        p.deferred.end_field();
        CHECK(first == p.a[0x20060]);
        p.deferred.end_field();
        CHECK(p.n().edges == 1);
        CHECK(p.n().resolved == 0);
    }
    SUBCASE("made exact on request") {
        p.deferred.prepare_access(0x20000, 0x60);
        CHECK(p.n().resolved == 0);
        p.deferred.prepare_access(0x20000, 0x61);
        CHECK(p.n().resolved == 1);
        CHECK(first == p.a[0x20060]);
    }
    SUBCASE("the guest's newer bytes survive") {
        SUBCASE("a resolve") {}
        SUBCASE("a field end") { p.deferred.end_field(); }
        p.a[0x20060] = 0x3D, first = 0x3D;
        // With them all the others at the edges: it can have written there what was there before,
        // as when it frees the picture and begins to use the memory for something else.
        constexpr std::size_t kEnd = 0x20060 + 1600 * 30;
        const auto keep = [&](std::size_t from, std::size_t to) { std::copy(p.b.begin() + from, p.b.begin() + to, p.a.begin() + from); };
        keep(0x20060, 0x20060 + 4096 - page);
        keep(kEnd - (reinterpret_cast<std::uintptr_t>(p.b.data() + kEnd) & 4095), kEnd);
        end_fields(kFields);
        CHECK(p.n().faults == 0);
    }
    SUBCASE("and a later copy replaces them") {
        p.a[0x20060] = 0x3D, first = 0x3D;
        p.copy(0x20060, {204, 164, 200, 120}, 1600, kRgb565);
    }
    SUBCASE("a small copy on the edge page") {
        p.copy(0x20040 - 0x40, {4, 4, 2, 2}, 64, 12u << 3);
        p.fill(5);
        p.copy(0x20060, {204, 164, 200, 120}, 1600, kRgb565);
        end_fields(kFields);
        CHECK(first == p.a[0x20060]);
    }
    p.deferred.resolve_all();
    CHECK((p.a == p.b));
}

TEST_CASE("replaced, neighbouring and overlapping deferred copies") {
    if (!gx::DeferredCopies::available()) return;
    Pair p;
    SUBCASE("the same place is never read back") {
        for (unsigned i = 0; i < 4; ++i) {
            p.copy(0x20000, {0, 0, 608, 448}, 1216, kXfb);
            p.fill(20 + i);
        }
        CHECK(p.n().dropped == 3);
        CHECK(p.n().resolved == 0);
    }
    SUBCASE("small copies share a page") {
        // Two of them before the end of a host page, wherever the vector starts in one.
        const auto end = 0x21000u - static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(p.b.data()) & 0xFE0u);
        const auto first = end - 0x100;
        for (std::uint32_t i = 0; i < 11; ++i)
            p.copy(first + 0x80 * i, {static_cast<int>(8 * i), 40, 2, 2}, 64, 12u << 3);
        CHECK(p.n().deferred == 11);
        CHECK(static_cast<volatile std::uint8_t&>(p.b[first + 4]) == p.a[first + 4]);
        // The copies on the first page only; the second page is still protected.
        CHECK(p.n().resolved == 2);
    }
    SUBCASE("another shape over part of it") {
        p.copy(0x20000, {0, 0, 608, 448}, 1216, kXfb);
        p.fill(30);
        p.copy(0x24000, {16, 16, 64, 64}, 1024, kRgb565);
        CHECK(p.n().resolved == 1);
    }
    SUBCASE("a picture replaced piece by piece, some of it read in between") {
        for (unsigned i = 0; i < 12; ++i) {
            // The pages at both ends hold data of the guest too.
            constexpr std::uint32_t kAt = 0x20720, kStride = 2048, kRgb5a3 = 10u << 3;
            p.copy(kAt, {0, 0, 256, 224}, kStride, kRgb5a3);
            p.fill(80 + 2 * i);
            const std::array<gx::Rect, 4> parts{{{0, 0, 128, 128}, {128, 0, 128, 128}, {0, 128, 128, 96}, {128, 128, 128, 96}}};
            for (unsigned part = 0; part < 4; ++part) {
                const auto& r = parts[(part + i) % 4];
                const auto at = kAt + static_cast<std::uint32_t>(r.y / 4 * 2048 + r.x * 8);
                p.copy(at, r, kStride, kRgb5a3);
                if (i % 3 == 1 && part == i / 3) {  // the guest reads a byte, or writes one
                    const auto byte = kAt + 0x3000 * (i + 1) + 5;
                    CHECK(static_cast<volatile std::uint8_t&>(p.b[byte]) == p.a[byte]);
                }
                if (i % 3 == 2 && part == i / 3) {
                    // At an edge, which is not protected: its own data beside the copy.
                    for (auto* ram : {&p.a, &p.b}) (*ram)[kAt - 3] = static_cast<std::uint8_t>(i), (*ram)[kAt + kStride * 56 + 9] = static_cast<std::uint8_t>(i);
                }
            }
            if (i % 3 == 0) CHECK(p.n().dropped >= 1 + i / 3);
            p.fill(81 + 2 * i);
        }
    }
    SUBCASE("interleaved rows") {
        p.copy(0x20000, {0, 0, 640, 200}, 2560, kXfb);
        p.fill(31);
        p.copy(0x20500, {0, 200, 640, 200}, 2560, kXfb);
    }
    SUBCASE("at the very end of MEM1") {
        p.copy(0x200000 - 8 * 64, {0, 0, 32, 8}, 256, kRgb565);
    }
    SUBCASE("more than the limit") {
        for (std::uint32_t i = 0; i < 80; ++i) p.copy(0x20000 + 0x1000 * i, {static_cast<int>(i), 0, 8, 8}, 64, kRgb565);
    }
    p.deferred.resolve_all();
    CHECK((p.a == p.b));
}

TEST_CASE("the texture cache draws from a deferred copy without MEM1") {
    if (!gx::DeferredCopies::available()) return;
    Pair p;
    gx::TextureCache sync(*p.sync), async(*p.async);
    async.set_before_read([&](std::uint32_t at, std::size_t n) { p.deferred.prepare_access(at, n); });
    async.set_resident([&](std::uint32_t at, TextureFormat f, int w, int h, unsigned levels) {
        return p.deferred.texture(at, f, w, h, levels);
    });
    p.bp(0x88, 4u << 20 | 199u | 119u << 10);  // 200x120 RGB565
    p.bp(0x94, 0x20000 >> 5);
    for (unsigned i = 0; i < 3; ++i) {
        p.copy(0x20000, {204, 164, 200, 120}, 1600, kRgb565);
        CHECK((show(*p.sync, sync.get(p.sa, 0), 200, 120) == show(*p.async, async.get(p.sb, 0), 200, 120)));
        CHECK(p.n().gpu_textures == i + 1);
        CHECK(p.n().resolved == 0);
        p.fill(40 + i);
    }
    // Once the guest writes to it, the texture comes from MEM1 again. The handle a draw took
    // before that keeps its content until the next copy.
    const auto before = async.get(p.sb, 0);
    const auto old = show(*p.async, before, 200, 120);
    p.a[0x24000] ^= 0xFF, p.b[0x24000] ^= 0xFF;
    CHECK(p.n().resolved == 1);
    CHECK((show(*p.async, before, 200, 120) == old));
    CHECK((show(*p.sync, sync.get(p.sa, 0), 200, 120) == show(*p.async, async.get(p.sb, 0), 200, 120)));
    CHECK(p.n().gpu_textures == 4);
    p.deferred.resolve_all();
    CHECK((p.a == p.b));
}

TEST_CASE("of two copies at an address the texture cache draws from the newer one") {
    if (!gx::DeferredCopies::available()) return;
    Pair p;
    gx::TextureCache sync(*p.sync), async(*p.async);
    async.set_before_read([&](std::uint32_t at, std::size_t n) { p.deferred.prepare_access(at, n); });
    async.set_resident([&](std::uint32_t at, TextureFormat f, int w, int h, unsigned levels) {
        return p.deferred.texture(at, f, w, h, levels);
    });
    p.copy(0x20000, {0, 0, 256, 256}, 2048, kRgb565);
    p.fill(50);
    p.copy(0x20000, {0, 0, 128, 128}, 1024, kRgb565);
    p.bp(0x88, 4u << 20 | 127u | 127u << 10);
    p.bp(0x94, 0x20000 >> 5);
    CHECK((show(*p.sync, sync.get(p.sa, 0), 128, 128) == show(*p.async, async.get(p.sb, 0), 128, 128)));
    CHECK(p.n().gpu_textures == 1);
    CHECK(p.n().resolved == 0);
    p.fill(51);
    p.copy(0x24000, {0, 0, 128, 128}, 1024, kRgb565);  // over the end of the second and more of the first
    CHECK(p.n().resolved == 0);
    p.deferred.resolve_all();
    CHECK((p.a == p.b));
}

TEST_CASE("copies into a part of a texture are drawn over the rest of it") {
    if (!gx::DeferredCopies::available()) return;
    GuestRam ram(0x100000);
    REQUIRE(!ram.alias().empty());
    const auto sync = gx::make_d3d11_backend(true), async = gx::make_d3d11_backend(true);
    std::vector<std::uint8_t> expected(0x100000);
    constexpr std::uint32_t kAt = 0x20060, kStride = 2048, kRgb5a3 = 10u << 3;
    for (std::uint32_t i = 0; i < 256 * 256 * 2; ++i) expected[kAt + i] = static_cast<std::uint8_t>(i * 7 + i / 1024);
    std::ranges::copy(expected, ram.data());
    gx::State sa{expected}, sb{ram.alias()};
    gx::DeferredCopies deferred{*async, ram.bytes(), ram.alias()};
    gx::TextureCache cache_a(*sync), cache_b(*async);
    cache_b.set_before_read([&](std::uint32_t at, std::size_t n) { deferred.prepare_access(at, n); });
    cache_b.set_resident([&](std::uint32_t at, TextureFormat f, int w, int h, unsigned levels) { return deferred.texture(at, f, w, h, levels); });
    cache_b.set_overlay({[&](std::uint32_t at, TextureFormat f, int w, int h) { return deferred.can_overlay(at, f, w, h); },
                         [&](std::uint32_t at, TextureFormat f, int w, int h, gx::TextureHandle base, std::uint64_t version) {
                             return deferred.overlay(at, f, w, h, base, version);
                         }});
    const auto bp = [&](std::uint8_t reg, std::uint32_t value) {
        for (auto* state : {&sa, &sb}) state->load_bp(std::uint32_t{reg} << 24 | value);
    };
    bp(0x53, 21u << 12 | 22u << 18), bp(0x54, 21), bp(0x4E, 256);
    bp(0x88, 5u << 20 | 255u | 255u << 10);
    bp(0x94, kAt >> 5);
    const auto copy = [&](int x, int y, int height, std::uint32_t command) {
        bp(0x49, static_cast<std::uint32_t>(x | y << 10));
        bp(0x4A, static_cast<std::uint32_t>(31 | (height - 1) << 10));
        bp(0x4B, (kAt + static_cast<std::uint32_t>(y / 4) * kStride + static_cast<std::uint32_t>(x) * 8) >> 5);
        bp(0x4D, kStride >> 5);
        gx::efb_copy(sa, *sync, expected, command, 0);
        gx::efb_copy(sb, *async, ram.bytes(), command, 0, {}, &deferred);
    };
    const auto same = [&] { return show(*sync, cache_a.get(sa, 0), 256, 256) == show(*async, cache_b.get(sb, 0), 256, 256); };
    for (unsigned i = 0; i < 4; ++i) {
        fill_efb(*sync, 60 + i), fill_efb(*async, 60 + i);
        copy(32, 64, 32, kRgb5a3), copy(64, 64, 32, kRgb5a3), copy(128, 200, 32, kRgb5a3);
        CHECK(same());
        CHECK(same());
        CHECK(deferred.counters().resolved == 0);
    }
    // The rest of it changes.
    expected[kAt + 0x18] ^= 0x55, ram.bytes()[kAt + 0x18] ^= 0x55;
    CHECK(same());
    CHECK(deferred.counters().resolved == 0);
    // With a copy of another format there it cannot be done.
    copy(0, 0, 8, kRgb565);
    CHECK(same());
    CHECK(deferred.counters().resolved == 4);
    deferred.resolve_all();
    CHECK(std::ranges::equal(ram.bytes(), expected));
}

// Spider-Man 2 copies the screen in four parts to one texture, and an environment map with its
// smaller levels.
TEST_CASE("the texture cache draws from several deferred copies without MEM1") {
    if (!gx::DeferredCopies::available()) return;
    Pair p;
    gx::TextureCache sync(*p.sync), async(*p.async);
    async.set_before_read([&](std::uint32_t at, std::size_t n) { p.deferred.prepare_access(at, n); });
    async.set_resident([&](std::uint32_t at, TextureFormat f, int w, int h, unsigned levels) {
        return p.deferred.texture(at, f, w, h, levels);
    });
    const auto same = [&](int w, int h, unsigned level = 0) {
        return show(*p.sync, sync.get(p.sa, 0), w, h, level) == show(*p.async, async.get(p.sb, 0), w, h, level);
    };
    SUBCASE("a picture in four parts") {
        p.bp(0x88, 5u << 20 | 254u | 221u << 10);  // 255x222 RGB5A3, in tiles 256x224
        p.bp(0x94, 0x20000 >> 5);
        constexpr std::uint32_t kStride = 2048, kRgb5a3 = 10u << 3;
        const auto parts = [&](bool all) {
            p.copy(0x20000, {0, 0, 128, 128}, kStride, kRgb5a3);
            p.copy(0x20000 + 1024, {128, 0, 128, 128}, kStride, kRgb5a3);
            p.copy(0x20000 + 32 * kStride, {0, 128, 128, 96}, kStride, kRgb5a3);
            if (all) p.copy(0x20000 + 32 * kStride + 1024, {128, 128, 128, 96}, kStride, kRgb5a3);
        };
        for (unsigned i = 0; i < 3; ++i) {
            parts(true);
            CHECK(same(255, 222));
            CHECK(same(255, 222));
            CHECK(p.n().resolved == 0);
            CHECK(p.n().gpu_textures == 2 * (i + 1));
            p.fill(50 + i);
        }
        // With one part changed by the guest it is MEM1's again.
        p.a[0x20000 + 1024 + 40 * kStride] ^= 0xFF, p.b[0x20000 + 1024 + 40 * kStride] ^= 0xFF;
        CHECK(p.n().resolved > 0);
        CHECK(same(255, 222));
        CHECK(p.n().gpu_textures == 6);
        // Nor with one missing.
        p.deferred.resolve_all();
        p.fill(60);
        parts(false);
        CHECK(same(255, 222));
        CHECK(p.n().gpu_textures == 6);
    }
    SUBCASE("the levels of a mipmap") {
        p.bp(0x80, 1u << 5 | 1u << 4);              // nearest level
        p.bp(0x84, 64u << 8);                        // LOD 0 to 4
        p.bp(0x88, 4u << 20 | 127u | 127u << 10);  // 128x128 RGB565
        p.bp(0x94, 0x20000 >> 5);
        for (unsigned i = 0; i < 2; ++i) {
            std::uint32_t at = 0x20000;
            for (int size = 128, y = 0; size >= 8; y += size, size /= 2) {
                p.copy(at, {8, y, size, size}, static_cast<std::uint32_t>(size) * 8, kRgb565);
                at += static_cast<std::uint32_t>(size * size) * 2;
            }
            for (unsigned level = 0; level < 5; ++level) {
                CAPTURE(level);
                CHECK(same(128, 128, level));
            }
            CHECK(p.n().gpu_textures == 5 * (i + 1));  // (the small levels reach MEM1 in passing)
            p.fill(70 + i);
        }
    }
    p.deferred.resolve_all();
    CHECK((p.a == p.b));
}

// The picture for the window, opened by a second device as SDL's renderer does.
namespace {
void compare_shown(bool warp) {
    using Microsoft::WRL::ComPtr;
    const auto b = gx::make_d3d11_backend(warp);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, warp ? D3D_DRIVER_TYPE_WARP : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &device, nullptr, &context)));
    std::vector<std::uint8_t> ram(4 << 20);
    gx::DeferredCopies copies(*b, ram);
    constexpr std::uint32_t at = 0x10760, stride = 1216;
    for (unsigned round = 0; round < 3; ++round) {
        fill_efb(*b, 900 + round);
        copies.begin_copy();
        REQUIRE(copies.defer_xfb({0, 0, 608, 448}, at, stride, 1.0f, round ? 1.0f : 1.7f, 64));
        CHECK(copies.show(at + 32, stride, 608, 448).handle == nullptr);
        CHECK(copies.show(at, stride, 640, 448).handle == nullptr);
        CHECK(copies.show(at, stride, 608, 449).handle == nullptr);
        const auto picture = copies.show(at, stride, 608, 440);
        if (!picture.handle) {
            MESSAGE("this device cannot share textures");
            return;
        }
        CHECK(picture.width == 608);
        CHECK(picture.height == 440);
        ComPtr<ID3D11Texture2D> shared, staging;
        ComPtr<IDXGIKeyedMutex> lock;
        const auto opened = device->OpenSharedResource(picture.handle, IID_PPV_ARGS(&shared));
        if (warp && FAILED(opened)) {
            MESSAGE("WARP devices do not share textures");
            return;
        }
        REQUIRE(SUCCEEDED(opened));
        REQUIRE(SUCCEEDED(shared.As(&lock)));
        D3D11_TEXTURE2D_DESC desc;
        shared->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = desc.MiscFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &staging)));
        REQUIRE(lock->AcquireSync(0, 1000) == S_OK);
        context->CopyResource(staging.Get(), shared.Get());
        REQUIRE(SUCCEEDED(lock->ReleaseSync(0)));
        D3D11_MAPPED_SUBRESOURCE mapped{};
        REQUIRE(SUCCEEDED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
        copies.prepare_access(at, stride * 448);
        std::size_t wrong = 0;
        for (std::size_t y = 0; y < 440; ++y) {
            const auto* row = static_cast<const std::uint8_t*>(mapped.pData) + y * mapped.RowPitch;
            for (std::size_t x = 0; x < 608; ++x) {
                const auto* p = ram.data() + at + y * stride + (x & ~std::size_t{1}) * 2;
                const auto argb = yuv_to_argb(p[(x & 1) * 2], p[1], p[3]);
                wrong += row[4 * x] != ((argb >> 16) & 255) || row[4 * x + 1] != ((argb >> 8) & 255) ||
                         row[4 * x + 2] != (argb & 255) || row[4 * x + 3] != 255;
            }
        }
        context->Unmap(staging.Get(), 0);
        CHECK(wrong == 0);
        // Written to MEM1: from now on the bytes are the guest's.
        CHECK(copies.show(at, stride, 608, 440).handle == nullptr);
    }
    CHECK(copies.counters().shown == 3);
    // An edge byte the guest changed is not in the copy.
    copies.begin_copy();
    REQUIRE(copies.defer_xfb({0, 0, 608, 448}, at, stride, 1.0f, 1.0f, 64));
    ram[at] ^= 1;
    CHECK(copies.show(at, stride, 608, 448).handle == nullptr);
}
}  // namespace

// With three times the pixels, the middle one of each nine is where the console has its only one.
TEST_CASE("a larger EFB reads back as the console's, also through copies") {
    const auto console = gx::make_d3d11_backend(true), large = gx::make_d3d11_backend(true, false, {}, 3);
    std::vector<std::uint8_t> a(4 << 20), b(4 << 20);
    gx::DeferredCopies copies(*large, b);
    for (unsigned round = 0; round < 3; ++round) {
        for (auto* backend : {console.get(), large.get()}) {
            fill_efb(*backend, 40 + round);
            backend->clear({37, 21, 101, 57}, 0x80402010, 0x123456, true, true, true);
        }
        std::vector<std::uint32_t> one(640 * 528), other(640 * 528);
        console->read_color(kAll, one);
        large->read_color(kAll, other);
        CHECK((one == other));
        console->read_depth(kAll, one);
        large->read_depth(kAll, other);
        // Interpolated over more pixels, in floats: the last bits of the 24 can differ.
        std::int64_t most = 0;
        for (std::size_t i = 0; i < one.size(); ++i) most = std::max(most, std::abs(std::int64_t{one[i]} - other[i]));
        CHECK(most <= 4);

        constexpr std::uint32_t at = 0x10760, stride = 1280;
        REQUIRE(console->read_xfb(kAll, std::span(a).subspan(at), stride, 1.0f, 1.7f, 64));
        copies.begin_copy();
        REQUIRE(copies.defer_xfb(kAll, at, stride, 1.0f, 1.7f, 64));
        copies.resolve_all();
        CHECK((a == b));
    }
}

TEST_CASE("a texture copy of a larger EFB is a larger texture of the same image") {
    const auto large = gx::make_d3d11_backend(true, false, {}, 3);
    // Left half red, right half blue, with the edge in the middle of a console pixel.
    large->clear(kAll, 0xFF0000FF, 0, true, true, true);
    gx::DrawState draw;
    draw.pixel.stage[0].color = 0x08AFFF;  // the vertex colour
    draw.pixel.stage[0].alpha = 0x08BFF0;
    std::array<gx::ClipVertex, 6> v{};
    constexpr float corners[6][2]{{0, 1}, {1, 1}, {0, -1}, {0, -1}, {1, 1}, {1, -1}};
    for (std::size_t i = 0; i < v.size(); ++i) {
        v[i].pos[0] = corners[i][0] ? 1.0f : 2 * 100.5f / 640 - 1, v[i].pos[1] = corners[i][1], v[i].pos[3] = 1;
        v[i].color[0][2] = v[i].color[0][3] = 1;
    }
    large->draw(draw, v);
    gx::TextureCopy copy;
    copy.format = EfbCopyFormat::RGBA8;
    copy.efb_format = 1;
    copy.filter = {0, 64, 0};
    const auto ticket = large->begin_texture_copy(copy, {0, 0, 200, 80});
    REQUIRE(ticket != 0);
    // The console's size for the game...
    std::vector<std::uint32_t> texels(200 * 80);
    large->read_copy(ticket, texels);
    CHECK((texels[99] & 0xFFFFFF) == 0x0000FF);
    CHECK((texels[101] & 0xFFFFFF) == 0xFF0000);
    // ...and three times that to draw with: the middle pixel of the texture, seen from 1:1, is
    // still split where the edge was.
    const auto texture = large->copy_texture(ticket, copy.format, TextureFormat::RGBA8, 200, 80);
    REQUIRE(texture.id != 0);
    const auto drawn = show(*large, texture, 200, 80);
    CHECK((drawn[99] & 0xFFFFFF) == 0x0000FF);
    CHECK((drawn[101] & 0xFFFFFF) == 0xFF0000);
}

TEST_CASE("a shown copy is the picture the VI decodes from MEM1") { compare_shown(true); }
TEST_CASE("hardware: a shown copy is the picture the VI decodes from MEM1" * doctest::skip()) { compare_shown(false); }
TEST_CASE("hardware: a shown copy of a larger EFB is as large" * doctest::skip()) {
    const auto b = gx::make_d3d11_backend(false, false, {}, 3);
    std::vector<std::uint8_t> ram(4 << 20);
    gx::DeferredCopies copies(*b, ram);
    for (int round = 0; round < 3; ++round) {
        fill_efb(*b, 7);
        copies.begin_copy();
        REQUIRE(copies.defer_xfb({0, 0, 608, 448}, 0x10760, 1216, 1.0f, 1.0f, 64));
        const auto picture = copies.show(0x10760, 1216, 608, 440);
        REQUIRE(picture.handle != nullptr);
        // The first copy was made before anybody wanted to see it.
        CHECK(picture.width == (round ? 3 * 608 : 608));
        CHECK(picture.height == (round ? 3 * 440 : 440));
        copies.resolve_all();
    }
}
