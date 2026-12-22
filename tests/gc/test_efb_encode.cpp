// EFB copies to textures: the sampler (Dolphin's SampleEFB) and the tiled encoders.
#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <vector>

#include "gc/gx/gx_state.hpp"
#include "gc/gx/efb_encode.hpp"

using namespace ezy::gc;
using gx::EfbCopyFormat;

namespace {
constexpr std::uint32_t rgba(std::uint32_t r, std::uint32_t g, std::uint32_t b, std::uint32_t a) {
    return a << 24 | b << 16 | g << 8 | r;
}
std::uint32_t chan(std::uint32_t texel, int c) { return texel >> (8 * c) & 0xFF; }

// An 8x8 texel image with distinct channels; alpha cycles 223, 224, 0x60 (both RGB5A3 forms).
std::uint32_t texel(int x, int y) {
    const auto ux = static_cast<std::uint32_t>(x), uy = static_cast<std::uint32_t>(y);
    const std::uint32_t a = (x + y) % 3 == 0 ? 223 : (x + y) % 3 == 1 ? 224 : 0x60;
    return rgba(32 * ux + 4 * uy, 255 - 8 * uy - ux, 7 * ux + 9 * uy, a);
}
std::vector<std::uint32_t> image8x8() {
    std::vector<std::uint32_t> v;
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) v.push_back(texel(x, y));
    return v;
}

// The tiled layout, written as each texel's own address (not block by block as the encoder).
struct Layout {
    int bw, bh, block_bytes, bits;
};
Layout layout(EfbCopyFormat f) {
    switch (f) {
    case EfbCopyFormat::R4: return {8, 8, 32, 4};
    case EfbCopyFormat::R8_0x1: case EfbCopyFormat::R8: case EfbCopyFormat::G8: case EfbCopyFormat::B8:
    case EfbCopyFormat::A8: case EfbCopyFormat::RA4: return {8, 4, 32, 8};
    case EfbCopyFormat::RGBA8: return {4, 4, 64, 32};
    default: return {4, 4, 32, 16};
    }
}
// The bits of texel t in format f (RGBA8: a r g b).
std::uint32_t value(EfbCopyFormat f, std::uint32_t t) {
    const std::uint32_t r = chan(t, 0), g = chan(t, 1), b = chan(t, 2), a = chan(t, 3);
    switch (f) {
    case EfbCopyFormat::R4: return r >> 4;
    case EfbCopyFormat::R8_0x1: case EfbCopyFormat::R8: return r;
    case EfbCopyFormat::G8: return g;
    case EfbCopyFormat::B8: return b;
    case EfbCopyFormat::A8: return a;
    case EfbCopyFormat::RA4: return (a >> 4) << 4 | r >> 4;
    case EfbCopyFormat::RA8: return a << 8 | r;
    case EfbCopyFormat::RG8: return g << 8 | r;
    case EfbCopyFormat::GB8: return b << 8 | g;
    case EfbCopyFormat::RGB565: return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3;
    case EfbCopyFormat::RGB5A3:
        return a > 223 ? 0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | b >> 3
                       : (a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | b >> 4;
    case EfbCopyFormat::RGBA8: return a << 24 | r << 16 | g << 8 | b;
    }
    return 0;
}
// Reads texel (x, y) back from memory in format f.
std::uint32_t stored(const std::vector<std::uint8_t>& mem, EfbCopyFormat f, std::uint32_t dest, std::uint32_t stride,
                     int x, int y) {
    const Layout l = layout(f);
    const std::size_t block = dest + static_cast<std::size_t>(y / l.bh) * stride +
                              static_cast<std::size_t>(x / l.bw * l.block_bytes);
    const int in = (y % l.bh) * l.bw + x % l.bw;
    switch (l.bits) {
    case 4: {
        const std::uint8_t byte = mem[block + static_cast<std::size_t>(in / 2)];
        return in % 2 == 0 ? byte >> 4 : byte & 0xFu;
    }
    case 8: return mem[block + static_cast<std::size_t>(in)];
    case 16: return std::uint32_t{mem[block + 2 * static_cast<std::size_t>(in)]} << 8 | mem[block + 2 * static_cast<std::size_t>(in) + 1];
    default: {
        const std::size_t ar = block + 2 * static_cast<std::size_t>(in), gb = ar + 32;
        return std::uint32_t{mem[ar]} << 24 | std::uint32_t{mem[ar + 1]} << 16 | std::uint32_t{mem[gb]} << 8 | mem[gb + 1];
    }
    }
}

// The EFB in `area` from a pixel function.
std::vector<std::uint32_t> efb(gx::Rect area, const std::function<std::uint32_t(int, int)>& pixel) {
    std::vector<std::uint32_t> v;
    for (int y = area.y; y < area.y + area.height; ++y)
        for (int x = area.x; x < area.x + area.width; ++x) v.push_back(pixel(x, y));
    return v;
}
std::uint32_t pattern(int x, int y) {
    const auto ux = static_cast<std::uint32_t>(x), uy = static_cast<std::uint32_t>(y);
    return rgba((ux * 7 + uy * 13) & 255, (ux * 3 + uy * 31) & 255, (ux + uy * 5) & 255, (ux * uy) & 255);
}
std::vector<std::uint32_t> sample(const gx::TextureCopy& c, gx::Rect src, const std::function<std::uint32_t(int, int)>& pixel) {
    const gx::Rect area = gx::texture_copy_area(c, src);
    return gx::sample_texture_copy(c, src, area, efb(area, pixel));
}
}  // namespace

TEST_CASE("the copy format comes from UPE_Copy bits 3-6") {
    const EfbCopyFormat expected[] = {EfbCopyFormat::R4,  EfbCopyFormat::R8,     EfbCopyFormat::R8_0x1, EfbCopyFormat::G8,
                                      EfbCopyFormat::RA4, EfbCopyFormat::B8,     EfbCopyFormat::RA8,    EfbCopyFormat::RG8,
                                      EfbCopyFormat::RGB565, EfbCopyFormat::GB8, EfbCopyFormat::RGB5A3};
    for (std::uint32_t fmt = 0; fmt < 11; ++fmt) CHECK(gx::efb_copy_format(fmt << 3, 0) == expected[fmt]);
    CHECK(gx::efb_copy_format(12u << 3 | 1u << 14 | 7, 0) == EfbCopyFormat::RGBA8);
    CHECK(gx::efb_copy_format(14u << 3, 0) == EfbCopyFormat::A8);
    CHECK_THROWS_AS((void)gx::efb_copy_format(11u << 3, 0x1234), gx::GxError);
    CHECK_THROWS_AS((void)gx::efb_copy_format(13u << 3, 0), gx::GxError);
    CHECK_THROWS_AS((void)gx::efb_copy_format(15u << 3, 0), gx::GxError);
    CHECK(gx::efb_copy_texture_format(EfbCopyFormat::R4) == gx::TextureFormat::I4);
    CHECK(gx::efb_copy_texture_format(EfbCopyFormat::A8) == gx::TextureFormat::I8);
    CHECK(gx::efb_copy_texture_format(EfbCopyFormat::RA4) == gx::TextureFormat::IA4);
    CHECK(gx::efb_copy_texture_format(EfbCopyFormat::GB8) == gx::TextureFormat::IA8);
    CHECK(gx::efb_copy_texture_format(EfbCopyFormat::RGB5A3) == gx::TextureFormat::RGB5A3);

    gx::TextureCopy c;
    const auto s = gx::texture_copy_size(c, gx::Rect{3, 2, 9, 5});
    CHECK((s.width == 9 && s.height == 5 && s.padded_width == 12 && s.padded_height == 8));
    c.format = EfbCopyFormat::R4;
    CHECK(gx::texture_copy_size(c, gx::Rect{0, 0, 9, 5}).padded_width == 16);
    c.half = true;
    const auto h = gx::texture_copy_size(c, gx::Rect{0, 0, 9, 5});
    CHECK((h.width == 4 && h.height == 2 && h.padded_width == 8 && h.padded_height == 8));
}

TEST_CASE("packed colour and depth copies preserve unaligned strides and high bits") {
    std::vector<std::uint32_t> source(16 * 12);
    std::uint32_t seed = 1;
    for (auto& pixel : source) pixel = (seed = seed * 1664525u + 1013904223u);
    for (auto f : {EfbCopyFormat::A8, EfbCopyFormat::RG8, EfbCopyFormat::RGB565}) {
        CAPTURE(static_cast<int>(f));
        std::vector<std::uint8_t> mem(3 * 135 + 1, 0xCD);
        gx::encode_efb_copy(f, source, 16, 12, mem, 1, 135);
        for (int y = 0; y < 12; ++y)
            for (int x = 0; x < 16; ++x)
                CHECK(stored(mem, f, 1, 135, x, y) == value(f, source[static_cast<std::size_t>(16 * y + x)]));
        for (int row = 0; row < 3; ++row)
            CHECK(mem[static_cast<std::size_t>(135 * (row + 1))] == 0xCD);
        CHECK(mem.front() == 0xCD);
    }
}

TEST_CASE("RGBA8 texture copy round trips unaligned full tiles and cropped edges") {
    const auto source = image8x8();
    std::vector<std::uint8_t> data(257, 0xCB);
    gx::encode_efb_copy(EfbCopyFormat::RGBA8, source, 8, 8, data, 1, 128);
    CHECK(data.front() == 0xCB);
    const auto bytes = std::span(data).subspan(1);
    CHECK(gx::decode_texture(gx::TextureFormat::RGBA8, 8, 8, bytes) == source);
    const auto cropped = gx::decode_texture(gx::TextureFormat::RGBA8, 7, 5, bytes);
    REQUIRE(cropped.size() == 35);
    for (unsigned y = 0; y < 5; ++y)
        for (unsigned x = 0; x < 7; ++x) CHECK(cropped[y * 7 + x] == source[y * 8 + x]);
}

TEST_CASE("texture copy encodes the format at the destination") {
    const auto texels = image8x8();
    constexpr std::uint32_t kDest = 0x400, kStride = 256;
    const EfbCopyFormat formats[] = {EfbCopyFormat::R4,  EfbCopyFormat::R8_0x1, EfbCopyFormat::RA4,    EfbCopyFormat::RA8,
                                     EfbCopyFormat::RGB565, EfbCopyFormat::RGB5A3, EfbCopyFormat::RGBA8, EfbCopyFormat::A8,
                                     EfbCopyFormat::R8,  EfbCopyFormat::G8,     EfbCopyFormat::B8,     EfbCopyFormat::RG8,
                                     EfbCopyFormat::GB8};
    for (const EfbCopyFormat f : formats) {
        CAPTURE(static_cast<int>(f));
        std::vector<std::uint8_t> mem(0x1000, 0xAA);
        gx::encode_efb_copy(f, texels, 8, 8, mem, kDest, kStride);
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) CHECK(stored(mem, f, kDest, kStride, x, y) == value(f, texel(x, y)));
        // Only the blocks change: before, between the rows of blocks and after.
        const Layout l = layout(f);
        const auto row_bytes = static_cast<std::size_t>(8 / l.bw * l.block_bytes);
        const auto rows = static_cast<std::size_t>(8 / l.bh);
        CHECK(std::all_of(mem.begin(), mem.begin() + kDest, [](std::uint8_t b) { return b == 0xAA; }));
        for (std::size_t r = 0; r < rows; ++r) {
            const auto end = mem.begin() + static_cast<std::ptrdiff_t>(kDest + r * kStride + row_bytes);
            CHECK(std::all_of(end, end + static_cast<std::ptrdiff_t>(kStride - row_bytes), [](std::uint8_t b) { return b == 0xAA; }));
        }
    }
    // A few bytes by hand: texel (0, 0) is r 0, g 255, b 0, a 223; (1, 0) r 32, g 254, b 7, a 224.
    std::vector<std::uint8_t> mem(0x1000, 0xAA);
    const auto bytes = [&](EfbCopyFormat f, std::vector<std::uint8_t> expected) {
        gx::encode_efb_copy(f, texels, 8, 8, mem, kDest, kStride);
        return std::equal(expected.begin(), expected.end(), mem.begin() + kDest);
    };
    CHECK(bytes(EfbCopyFormat::R4, {0x02}));
    CHECK(bytes(EfbCopyFormat::RA4, {0xD0, 0xE2}));
    CHECK(bytes(EfbCopyFormat::RA8, {223, 0, 224, 32}));
    CHECK(bytes(EfbCopyFormat::RGB565, {0x07, 0xE0, 0x27, 0xE0}));
    CHECK(bytes(EfbCopyFormat::RGB5A3, {0x60, 0xF0, 0x93, 0xE0}));
    CHECK(bytes(EfbCopyFormat::RGBA8, {223, 0, 224, 32}));
    CHECK((mem[kDest + 32] == 255 && mem[kDest + 33] == 0 && mem[kDest + 34] == 254 && mem[kDest + 35] == 7));

    SUBCASE("errors write nothing") {
        std::vector<std::uint8_t> small(0x500, 0xAA);
        CHECK_THROWS_AS(gx::encode_efb_copy(EfbCopyFormat::RGBA8, texels, 8, 8, small, 0x400, 256), gx::GxError);
        CHECK_THROWS_AS(gx::encode_efb_copy(EfbCopyFormat::R8, texels, 8, 8, small, 0, 0x500), gx::GxError);  // 2nd row
        CHECK_THROWS_AS(gx::encode_efb_copy(EfbCopyFormat::RGBA8, texels, 8, 6, small, 0, 32), gx::GxError);
        CHECK_THROWS_AS(gx::encode_efb_copy(EfbCopyFormat::RGBA8, texels, 4, 4, small, 0, 64), gx::GxError);
        CHECK(std::all_of(small.begin(), small.end(), [](std::uint8_t b) { return b == 0xAA; }));
    }
}

TEST_CASE("the copy sampler: pixel formats, the copy filter, gamma, intensity and depth") {
    gx::TextureCopy c;  // RGBA8 from RGB8_Z24, no filter, no clamp
    const gx::Rect src{2, 1, 4, 2};
    // The rows one above and below the 4 x 4 padded texels: 0..5.
    CHECK(gx::texture_copy_area(c, src) == gx::Rect{2, 0, 4, 6});
    auto t = sample(c, src, pattern);
    REQUIRE(t.size() == 16);
    for (int y = 0; y < 4; ++y)  // rows 2 and 3 are the padding, read past the rectangle
        for (int x = 0; x < 4; ++x) CHECK(t[static_cast<std::size_t>(y * 4 + x)] == (pattern(2 + x, 1 + y) | 0xFF000000u));
    CHECK_THROWS_AS((void)gx::sample_texture_copy(c, src, gx::Rect{2, 0, 4, 5}, efb(gx::Rect{2, 0, 4, 5}, pattern)), gx::GxError);

    SUBCASE("the SDK's filter, with the top clamped to the rectangle") {
        c.filter = {21, 22, 21};
        c.clamp_top = true;
        CHECK(gx::texture_copy_area(c, src) == gx::Rect{2, 1, 4, 5});
        t = sample(c, src, pattern);
        for (int y = 0; y < 4; ++y)
            for (int x = 0; x < 4; ++x) {
                const std::uint32_t above = pattern(2 + x, std::max(1, y)), row = pattern(2 + x, 1 + y),
                                    below = pattern(2 + x, 2 + y);
                std::uint32_t expected = 0xFF000000u;
                for (int ch = 0; ch < 3; ++ch) {
                    const std::uint32_t v = (21 * chan(above, ch) + 22 * chan(row, ch) + 21 * chan(below, ch)) >> 6;
                    expected |= std::min(v & 0x1FFu, 255u) << (8 * ch);
                }
                CHECK(t[static_cast<std::size_t>(y * 4 + x)] == expected);
            }
        // Texel (0, 0): the row above is clamped to row 1 itself. pattern(2, 1) red 27, (2, 2) red 40:
        // (43 * 27 + 21 * 40) >> 6 = 2001 >> 6 = 31.
        CHECK(chan(t[0], 0) == 31u);
    }
    SUBCASE("a filter summing past 128 wraps at 512, then clamps") {
        c.filter = {63, 63, 63};  // 255 * 189 >> 6 = 753, & 0x1FF = 241
        t = sample(c, src, [](int, int) { return 0xFFFFFFFFu; });
        CHECK(t[5] == 0xFFF1F1F1u);
        c.filter = {64, 64, 0};  // 510 -> 255
        t = sample(c, src, [](int, int) { return 0xFFFFFFFFu; });
        CHECK(t[5] == 0xFFFFFFFFu);
    }
    SUBCASE("gamma") {
        c.gamma = 2.2f;  // round(pow(128 / 255, 1 / 2.2) * 255) = 186
        t = sample(c, src, [](int, int) { return rgba(128, 128, 128, 7); });
        CHECK(t[0] == rgba(186, 186, 186, 255));
        c.gamma = 1.7f;  // 64 -> 113
        t = sample(c, src, [](int, int) { return rgba(64, 64, 64, 7); });
        CHECK(t[0] == rgba(113, 113, 113, 255));
    }
    SUBCASE("intensity: Y, U, V rounded at the half") {
        c.intensity = true;
        t = sample(c, src, [](int, int) { return 0xFFFFFFFFu; });
        CHECK(t[0] == rgba(235, 128, 128, 255));
        // Red: Y (16830 + 4096) = 20926 -> 81 + 1; U 23078 -> 90; V 61328 -> 239 + 1.
        t = sample(c, src, [](int, int) { return rgba(255, 0, 0, 255); });
        CHECK(t[0] == rgba(82, 90, 240, 255));
    }
    SUBCASE("RGBA6 and RGB565 EFBs") {
        const auto px = [](int, int) { return rgba(0x81, 0x40, 0xFE, 0x7F); };
        c.efb_format = 1;
        CHECK(sample(c, src, px)[0] == rgba(0x82, 0x41, 0xFF, 0x7D));
        c.efb_format = 2;
        CHECK(sample(c, src, px)[0] == rgba(0x84, 0x41, 0xFF, 0xFF));
    }
    SUBCASE("depth: the 24 bits as red, green, blue, filtered like colour") {
        c.efb_format = 3;
        t = sample(c, src, [](int, int) { return 0x123456u; });
        CHECK(t[0] == rgba(0x12, 0x34, 0x56, 0xFF));
        c.filter = {0, 32, 0};
        t = sample(c, src, [](int, int) { return 0x123456u; });
        CHECK(t[0] == rgba(0x09, 0x1A, 0x2B, 0xFF));
    }
}

TEST_CASE("half-size copy box-filters 2x2") {
    gx::TextureCopy c;
    c.half = true;
    c.clamp_top = c.clamp_bottom = true;
    const gx::Rect src{0, 0, 4, 4};
    // 2 x 2 texels, padded to 4 x 4: columns 0..7; rows clamp to the rectangle's 0..3.
    CHECK(gx::texture_copy_area(c, src) == gx::Rect{0, 0, 8, 4});
    const auto red = [](int x, int y) { return rgba(static_cast<std::uint32_t>(10 + x + 2 * y), 0, 0, 0x40); };
    auto t = sample(c, src, red);
    REQUIRE(t.size() == 16);
    CHECK(t[0] == rgba(11, 0, 0, 255));  // (10 + 11 + 12 + 13) / 4 = 11.5, truncated
    CHECK(t[1] == rgba(13, 0, 0, 255));  // columns 2, 3: 13.5
    CHECK(t[8] == rgba(16, 0, 0, 255));  // padding row: row 3 only (clamped), columns 0, 1: 16.5
    c.efb_format = 1;                    // RGBA6 rounds to even before quantizing
    t = sample(c, src, red);
    CHECK(t[0] == rgba(12, 0, 0, 0x41));
    CHECK(t[1] == rgba(12, 0, 0, 0x41));  // 13.5 -> 14, then (14 & 0xFC) | 14 >> 6 = 12

    c.efb_format = 2;  // RGB565 rounds 159.5 up, expands 5/6/5 bits and forces opaque alpha.
    t = sample(c, src, [](int x, int) { return rgba(159u + (x & 1), 0x8D, 0xDB, 0x40); });
    for (auto pixel : t) CHECK(pixel == rgba(0xA5, 0x8E, 0xDE, 255));

    // Depth point-samples pixel (2 tx + 1, 2 ty + 1).
    c.efb_format = 3;
    t = sample(c, src, [](int x, int y) { return static_cast<std::uint32_t>(x + 256 * y); });
    CHECK(t[0] == rgba(0, 1, 1, 255));
    CHECK(t[1] == rgba(0, 1, 3, 255));
}

TEST_CASE("a filtered half-size copy reuses sampled rows at the EFB edge") {
    gx::TextureCopy c;
    c.half = true;
    c.clamp_bottom = true;
    c.filter = {16, 32, 16};

    // A 2x2 result padded to 4x4. Padding repeats the right edge of the EFB and
    // the bottom row of the source rectangle, including in the neighbouring taps.
    const gx::Rect src{636, 522, 4, 4};
    const auto texels = sample(c, src, [](int x, int y) {
        return rgba(static_cast<std::uint32_t>(4 * (x - 636) + 8 * (y - 520)), 0, 0, 0);
    });
    const std::uint32_t vertical[] = {20, 33, 39, 40}, horizontal[] = {2, 10, 12, 12};
    REQUIRE(texels.size() == 16);
    for (std::size_t y = 0; y < 4; ++y)
        for (std::size_t x = 0; x < 4; ++x)
            CHECK(texels[y * 4 + x] == rgba(vertical[y] + horizontal[x], 0, 0, 255));
}
