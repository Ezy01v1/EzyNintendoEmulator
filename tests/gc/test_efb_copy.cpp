#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "gc/gekko/gekko.hpp"
#include "gc/gx/backend.hpp"
#include "gc/gx/efb_copy.hpp"

using namespace ezy::gc;

namespace {
// 0xAABBGGRR, opaque.
constexpr std::uint32_t rgb(std::uint32_t r, std::uint32_t g, std::uint32_t b) { return 0xFF000000u | b << 16 | g << 8 | r; }
constexpr std::uint32_t kWhite = rgb(255, 255, 255), kBlack = rgb(0, 0, 0), kRed = rgb(255, 0, 0), kBlue = rgb(0, 0, 255);

bool bytes_are(const std::vector<std::uint8_t>& mem, std::uint32_t at, std::vector<std::uint8_t> expected) {
    return std::equal(expected.begin(), expected.end(), mem.begin() + at);
}
bool all_aa(const std::vector<std::uint8_t>& mem, std::uint32_t from, std::uint32_t to) {
    return std::all_of(mem.begin() + from, mem.begin() + to, [](std::uint8_t b) { return b == 0xAA; });
}
}  // namespace

TEST_CASE("XFB copy writes the rectangle at the stride") {
    std::vector<std::uint8_t> mem(0x10000, 0xAA);
    constexpr std::uint32_t kDest = 0x1000, kStride = 1280;
    // 4x2: white white black black / red red blue white.
    const std::vector<std::uint32_t> src = {kWhite, kWhite, kBlack, kBlack, kRed, kRed, kBlue, kWhite};
    gx::write_xfb_copy(mem, kDest, kStride, gx::Rect{100, 50, 4, 2}, 1.0f, src);

    // Y = round(66 r + 129 g + 25 b + 16) etc. (colours / 255), then * 255 / 256 rounded:
    //   white: Y 236 -> 235, U/V 128 -> 128   black: Y 16 -> 16
    //   red: Y 82 -> 82, U 90 -> 90, V 240 -> 239
    //   blue | white: Y 41 -> 41 and 236 -> 235; the average (0.5, 0.5, 1): U 184 -> 183, V 119 -> 119
    CHECK(bytes_are(mem, kDest, {235, 128, 235, 128, 16, 128, 16, 128}));
    CHECK(bytes_are(mem, kDest + kStride, {82, 90, 82, 239, 41, 183, 235, 119}));
    CHECK(all_aa(mem, 0, kDest));
    CHECK(all_aa(mem, kDest + 8, kDest + kStride));
    CHECK(all_aa(mem, kDest + kStride + 8, 0x10000));

    // The pixels' alpha does not matter.
    std::vector<std::uint8_t> mem2(0x2000, 0xAA);
    gx::write_xfb_copy(mem2, 0, 32, gx::Rect{0, 0, 2, 1}, 1.0f, std::vector<std::uint32_t>{0x00FFFFFFu, 0x12FFFFFFu});
    CHECK(bytes_are(mem2, 0, {235, 128, 235, 128}));
}

TEST_CASE("XFB copy: y scale, gamma and the filter sum") {
    std::vector<std::uint8_t> mem(0x1000, 0xAA);
    const std::vector<std::uint32_t> two_rows = {kWhite, kWhite, kBlack, kBlack};  // 2x2

    SUBCASE("a y scale of 2 makes 1 + (2 - 1) * 2 rows; row r reads floor((r + 0.5) / 2)") {
        CHECK(gx::xfb_copy_rows(2, 2.0f) == 3);
        gx::write_xfb_copy(mem, 0, 64, gx::Rect{0, 0, 2, 2}, 2.0f, two_rows);
        CHECK(bytes_are(mem, 0, {235, 128, 235, 128}));
        CHECK(bytes_are(mem, 64, {235, 128, 235, 128}));
        CHECK(bytes_are(mem, 128, {16, 128, 16, 128}));
        CHECK(all_aa(mem, 192, 0x1000));
    }
    SUBCASE("a y scale below 1 drops rows") {
        CHECK(gx::xfb_copy_rows(528, 0.5f) == 264);
        CHECK(gx::xfb_copy_rows(2, 0.5f) == 1);
        gx::write_xfb_copy(mem, 0, 64, gx::Rect{0, 0, 2, 2}, 0.5f, two_rows);
        CHECK(bytes_are(mem, 0, {16, 128, 16, 128}));  // row 0 reads floor(0.5 / 0.5) = row 1
        CHECK(all_aa(mem, 4, 0x1000));
    }
    SUBCASE("gamma 2.2: 128 -> round(pow(128 / 255, 1 / 2.2) * 255) = 186 -> Y 176 -> 175") {
        const std::uint32_t gray = rgb(128, 128, 128);
        gx::write_xfb_copy(mem, 0, 64, gx::Rect{0, 0, 2, 1}, 1.0f, std::vector<std::uint32_t>{gray, gray}, 2.2f);
        CHECK(bytes_are(mem, 0, {175, 128, 175, 128}));
    }
    SUBCASE("a filter sum of 32 halves the channels: (255 * 32) >> 6 = 127 -> Y 126 -> 126") {
        gx::write_xfb_copy(mem, 0, 64, gx::Rect{0, 0, 2, 1}, 1.0f, std::vector<std::uint32_t>{kWhite, kWhite}, 1.0f, 32);
        CHECK(bytes_are(mem, 0, {126, 128, 126, 128}));
    }
    SUBCASE("a filter sum over 64 keeps 9 bits, then saturates at 255 (Dolphin's & 0x1FF, min 255)") {
        // (255 * 100) >> 6 = 398 -> 255.
        gx::write_xfb_copy(mem, 0, 64, gx::Rect{0, 0, 2, 1}, 1.0f, std::vector<std::uint32_t>{kWhite, kWhite}, 1.0f, 100);
        CHECK(bytes_are(mem, 0, {235, 128, 235, 128}));
        // (255 * 441) >> 6 = 1757, & 0x1FF = 221 -> Y round(220 * 221 / 255) + 16 = 207 -> 206.
        gx::write_xfb_copy(mem, 0, 64, gx::Rect{0, 0, 2, 1}, 1.0f, std::vector<std::uint32_t>{kWhite, kWhite}, 1.0f, 441);
        CHECK(bytes_are(mem, 0, {206, 128, 206, 128}));
    }
}

TEST_CASE("XFB copy errors: odd width and an area past MEM1 write nothing") {
    std::vector<std::uint8_t> mem(0x1000, 0xAA);
    const std::vector<std::uint32_t> px(3, kWhite);
    CHECK_THROWS_AS(gx::write_xfb_copy(mem, 0, 64, gx::Rect{0, 0, 3, 1}, 1.0f, px), BusError);
    try {
        gx::write_xfb_copy(mem, 0xFF0, 64, gx::Rect{0, 0, 2, 2}, 1.0f, std::vector<std::uint32_t>(4, kWhite));
        FAIL("no error");
    } catch (const BusError& e) {
        CHECK(e.word_or_address == 0xFF0);
    }
    CHECK(all_aa(mem, 0, 0x1000));
}
