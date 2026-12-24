// Primitive assembly and culling (gc/gx/primitives.hpp) and the draw state from the GX
// registers (gc/gx/draw_state.hpp).
#include <doctest/doctest.h>

#include <bit>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <vector>

#include "gc/gx/draw_state.hpp"
#include "gc/gx/gx_state.hpp"
#include "gc/gx/primitives.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"

using namespace ezy::gc;
using gx::CullMode;
using gx::Primitive;

namespace {
// n vertices whose id (color[0][0]) is their index.
std::vector<gx::ClipVertex> numbered(int n) {
    std::vector<gx::ClipVertex> v(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        v[static_cast<std::size_t>(i)] = gx::ClipVertex{};
        v[static_cast<std::size_t>(i)].color[0][0] = static_cast<float>(i);
        v[static_cast<std::size_t>(i)].pos[3] = 1;
    }
    return v;
}
std::vector<int> ids(Primitive p, int n) {
    const auto in = numbered(n);
    const auto out = gx::assemble(static_cast<std::uint8_t>(p), in, CullMode::None);
    std::vector<int> r;
    for (const auto& v : out) r.push_back(static_cast<int>(v.color[0][0]));
    return r;
}
gx::ClipVertex xy(float x, float y) {
    gx::ClipVertex v{};
    v.pos[0] = x, v.pos[1] = y, v.pos[3] = 1;
    return v;
}
std::size_t kept(const std::vector<gx::ClipVertex>& tri, CullMode m) {
    return gx::assemble(static_cast<std::uint8_t>(Primitive::Triangles), tri, m).size() / 3;
}
void xff(gx::State& s, std::uint16_t addr, std::initializer_list<float> floats) {
    std::vector<std::uint32_t> v;
    for (const float f : floats) v.push_back(std::bit_cast<std::uint32_t>(f));
    s.load_xf(addr, v);
}
void bp(gx::State& s, std::uint8_t reg, std::uint32_t value) { s.load_bp(std::uint32_t{reg} << 24 | value); }
// The scissor as the SDK writes it: EFB pixels + 342, inclusive.
void scissor(gx::State& s, int left, int top, int right, int bottom, int off_x, int off_y) {
    bp(s, 0x20, static_cast<std::uint32_t>((left + 342) << 12 | (top + 342)));
    bp(s, 0x21, static_cast<std::uint32_t>((right + 342) << 12 | (bottom + 342)));
    bp(s, 0x59, static_cast<std::uint32_t>(((off_x + 342) >> 1) | ((off_y + 342) >> 1) << 10));
}
}  // namespace

TEST_CASE("every primitive type yields the expected triangles") {
    using V = std::vector<int>;
    // Quads: (0,1,2)(0,2,3) per 4 (IndexGenerator AddQuads); 3 left over make a triangle.
    CHECK(ids(Primitive::Quads, 8) == V{0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7});
    CHECK(ids(Primitive::Quads2, 8) == V{0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7});
    CHECK(ids(Primitive::Quads, 7) == V{0, 1, 2, 0, 2, 3, 4, 5, 6});
    CHECK(ids(Primitive::Quads, 6) == V{0, 1, 2, 0, 2, 3});
    CHECK(ids(Primitive::Quads, 3) == V{0, 1, 2});
    CHECK(ids(Primitive::Quads, 2).empty());
    CHECK(ids(Primitive::Triangles, 7) == V{0, 1, 2, 3, 4, 5});
    // Strip: odd triangles swap their last two vertices to keep the winding.
    CHECK(ids(Primitive::TriangleStrip, 5) == V{0, 1, 2, 1, 3, 2, 2, 3, 4});
    CHECK(ids(Primitive::TriangleStrip, 2).empty());
    CHECK(ids(Primitive::TriangleFan, 5) == V{0, 1, 2, 0, 2, 3, 0, 3, 4});
    CHECK(ids(Primitive::Triangles, 0).empty());
    for (const Primitive p : {Primitive::Lines, Primitive::LineStrip, Primitive::Points}) {
        CHECK_THROWS_AS(ids(p, 4), gx::GxError);
    }
}

TEST_CASE("lines and points become triangles of their width") {
    gx::LineStyle style;
    style.width = 100;
    style.height = 50;
    style.line = {2, 0.5f, 1};
    style.point = {10, 1, 2};
    const auto range = [](Primitive p, std::size_t n) { return std::vector{gx::PrimitiveRange{static_cast<std::uint8_t>(p), n}}; };

    // Triangles stay as they are.
    auto ranges = range(Primitive::Triangles, 3);
    std::vector<gx::ClipVertex> v(3);
    CHECK_FALSE(gx::widen(style, ranges, v));
    CHECK(v.size() == 3);

    // A flat line, 2 of 50 pixels high, or 4/50 of the screen from -1 to 1.
    v = {xy(-0.5f, 0), xy(0.5f, 0)};
    ranges = range(Primitive::Lines, 2);
    REQUIRE(gx::widen(style, ranges, v));
    REQUIRE(v.size() == 6);
    CHECK(ranges[0].count == 6);
    for (const auto& o : v) {
        CHECK(std::abs(o.pos[0]) == 0.5f);
        CHECK(std::abs(o.pos[1]) == doctest::Approx(2.0 / 50));
        CHECK(o.tex[0][0] == (o.pos[1] < 0 ? 0.5f : 0.0f));  // the texture runs from the top
        CHECK(o.tex[1][0] == 0);
    }
    // A steep one grows sideways, by the same on screen at any depth.
    v = {xy(0, -0.5f), xy(0.1f, 0.5f)};
    for (auto& o : v)
        for (float& c : o.pos) c *= 4;
    ranges = range(Primitive::LineStrip, 2);
    REQUIRE(gx::widen(style, ranges, v));
    CHECK(v[1].pos[0] / v[1].pos[3] == doctest::Approx(2.0 / 100));
    CHECK(v[1].pos[1] / v[1].pos[3] == doctest::Approx(-0.5));
    // Strips share their points; an odd one of a list is dropped.
    v.assign(5, xy(0, 0));
    ranges = range(Primitive::LineStrip, 5);
    CHECK(gx::widen(style, ranges, v));
    CHECK(v.size() == 24);
    v.assign(5, xy(0, 0));
    ranges = range(Primitive::Lines, 5);
    CHECK(gx::widen(style, ranges, v));
    CHECK(v.size() == 12);

    v = {xy(0.25f, 0.25f)};
    ranges = range(Primitive::Points, 1);
    REQUIRE(gx::widen(style, ranges, v));
    REQUIRE(v.size() == 6);
    CHECK(v[0].pos[0] == doctest::Approx(0.25 - 0.1));
    CHECK(v[0].pos[1] == doctest::Approx(0.25 + 0.2));
    CHECK(v[5].pos[0] == doctest::Approx(0.25 + 0.1));
    CHECK(v[5].pos[1] == doctest::Approx(0.25 - 0.2));
    CHECK(v[5].tex[1][0] == 1);
    CHECK(v[5].tex[1][1] == 1);
    CHECK(v[5].tex[0][0] == 0);
}

TEST_CASE("a primitive with skipped vertices is assembled from the vertices loaded") {
    // A quad whose 4th vertex had position index 0xFF: the loader gives 3 vertices, and
    // Dolphin's IndexGenerator, handed the loaded count, draws them as one triangle.
    CHECK(ids(Primitive::Quads, 3) == std::vector<int>{0, 1, 2});
    // A strip of 5 with one skipped is a strip of the 4 left.
    CHECK(ids(Primitive::TriangleStrip, 4) == std::vector<int>{0, 1, 2, 1, 3, 2});
}

TEST_CASE("culling follows the GameCube winding: back faces are counter-clockwise on screen") {
    const std::vector<gx::ClipVertex> ccw = {xy(-1, -1), xy(1, -1), xy(0, 1)};  // d = 4 > 0
    const std::vector<gx::ClipVertex> cw = {xy(-1, -1), xy(0, 1), xy(1, -1)};   // d = -4
    CHECK(kept(ccw, CullMode::None) == 1);
    CHECK(kept(ccw, CullMode::Back) == 0);
    CHECK(kept(ccw, CullMode::Front) == 1);
    CHECK(kept(ccw, CullMode::All) == 0);
    CHECK(kept(cw, CullMode::None) == 1);
    CHECK(kept(cw, CullMode::Back) == 1);
    CHECK(kept(cw, CullMode::Front) == 0);
    CHECK(kept(cw, CullMode::All) == 0);
    // w scales the determinant but keeps its sign when positive.
    auto ccw_w = ccw;
    for (auto& v : ccw_w) {
        for (float& c : v.pos) c *= 3;
    }
    CHECK(kept(ccw_w, CullMode::Back) == 0);
    // A strip keeps one winding: a clockwise quad as a strip stays whole under back culling.
    const std::vector<gx::ClipVertex> strip = {xy(-1, -1), xy(-1, 1), xy(1, -1), xy(1, 1)};
    CHECK(gx::assemble(static_cast<std::uint8_t>(Primitive::TriangleStrip), strip, CullMode::Back).size() == 6);
    CHECK(gx::assemble(static_cast<std::uint8_t>(Primitive::TriangleStrip), strip, CullMode::Front).empty());
}

TEST_CASE("draw state: viewport, scissor with offset, depth range and ZMODE") {
    gx::State s;
    xff(s, 0x101A, {320, -264, 16777215, 662, 606, 16777215});
    scissor(s, 0, 0, 639, 527, 0, 0);

    SUBCASE("the whole EFB") {
        const auto d = gx::draw_state(s);
        CHECK(d.viewport.x == 0);
        CHECK(d.viewport.y == 0);
        CHECK(d.viewport.width == 640);
        CHECK(d.viewport.height == 528);
        CHECK(d.viewport.min_depth == 0);
        CHECK(d.viewport.max_depth == 1);
        CHECK(d.scissor == gx::Rect{0, 0, 640, 528});
        CHECK_FALSE(d.depth.enable);
        CHECK_FALSE(d.depth.update);
    }
    SUBCASE("a scissor at (100, 50) with the offset moved with it") {
        // Scissor x 100..739 with offset 100: the EFB range is [0, 640); the viewport moves
        // by the offset: x = 662 - 442 - 320 = -100, y = 606 - (342 + 50) - 264 = -50.
        scissor(s, 100, 50, 739, 577, 100, 50);
        const auto d = gx::draw_state(s);
        CHECK(d.scissor == gx::Rect{0, 0, 640, 528});
        CHECK(d.viewport.x == -100);
        CHECK(d.viewport.y == -50);
        CHECK(d.viewport.width == 640);
        CHECK(d.viewport.height == 528);
    }
    SUBCASE("a scissor without an offset clips to its rectangle") {
        scissor(s, 100, 50, 199, 149, 0, 0);
        CHECK(gx::draw_state(s).scissor == gx::Rect{100, 50, 100, 100});
    }
    SUBCASE("left > right: nothing is drawn") {
        scissor(s, 200, 50, 199, 149, 0, 0);
        const auto d = gx::draw_state(s);
        CHECK(d.scissor.width * d.scissor.height == 0);
    }
    SUBCASE("depth range and a positive height") {
        // zRange 2^23, farZ 2^24 - 1: [farZ - zRange, farZ] / (2^24 - 1).
        xff(s, 0x101A, {320, 264, 8388608, 662, 342, 16777215});
        const auto d = gx::draw_state(s);
        CHECK(d.viewport.min_depth == doctest::Approx(8388607.0 / 16777215.0));
        CHECK(d.viewport.max_depth == 1);
        // ht > 0: y = 342 - 342 + 264 = 264, height -528 -> y = 264 - 528 = -264, height 528.
        CHECK(d.viewport.y == -264);
        CHECK(d.viewport.height == 528);
        // Reversed (zRange < 0): farZ is the near end. [8388607, 8388607 + 8388608].
        xff(s, 0x101C, {-8388608, 662, 342, 8388607});
        CHECK(gx::draw_state(s).viewport.min_depth == doctest::Approx(8388607.0 / 16777215.0));
        CHECK(gx::draw_state(s).viewport.max_depth == 1);
    }
    SUBCASE("the SDK's 2^24 range is clamped; a wider one moves the vertices") {
        xff(s, 0x101C, {16777216, 662, 606, 16777216});  // MKDD's zRange = farZ = 2^24
        auto d = gx::draw_state(s);
        CHECK(d.viewport.min_depth == 0);
        CHECK(d.viewport.max_depth == 1);
        CHECK(d.depth_scale == 1);
        // Twice the buffer's range, half of it below 0: z / w of 0.5 is depth 0, 1 is the end.
        xff(s, 0x101C, {33554430, 662, 606, 16777215});
        d = gx::draw_state(s);
        CHECK(d.viewport.min_depth == 0);
        CHECK(d.viewport.max_depth == 1);
        std::vector<gx::ClipVertex> v(3);
        for (int i = 0; i < 3; ++i) {
            v[static_cast<std::size_t>(i)].pos[2] = static_cast<float>(i);
            v[static_cast<std::size_t>(i)].pos[3] = 2;
        }
        gx::stretch_depth(d, v);
        CHECK(v[0].pos[2] == doctest::Approx(-2));
        CHECK(v[1].pos[2] == doctest::Approx(0));
        CHECK(v[2].pos[2] == doctest::Approx(2));
        xff(s, 0x101C, {std::numeric_limits<float>::infinity()});
        CHECK_THROWS_AS(gx::draw_state(s), gx::GxError);
    }
    SUBCASE("ZMODE") {
        bp(s, 0x40, 1u | 3u << 1 | 1u << 4);  // test on, LessEqual, update
        auto d = gx::draw_state(s);
        CHECK(d.depth.enable);
        CHECK(d.depth.func == gx::CompareFunc::LessEqual);
        CHECK(d.depth.update);
        bp(s, 0x40, 6u << 1 | 1u << 4);  // test off: no update either
        d = gx::draw_state(s);
        CHECK_FALSE(d.depth.enable);
        CHECK_FALSE(d.depth.update);
    }
    SUBCASE("cull mode, swapped by a mirrored x") {
        bp(s, 0x00, 1u << 14);
        CHECK(gx::cull_mode(s) == CullMode::Back);
        bp(s, 0x00, 2u << 14);
        CHECK(gx::cull_mode(s) == CullMode::Front);
        xff(s, 0x101A, {-320});
        CHECK(gx::cull_mode(s) == CullMode::Back);
        bp(s, 0x00, 3u << 14);
        CHECK(gx::cull_mode(s) == CullMode::All);
    }
}

// Dolphin's reference for culling with a mirrored viewport, the software renderer's
// Clipper.cpp IsBackface: the winding of the projected (not yet mirrored) positions, inverted
// when ht > 0, and not for wd < 0. transform() mirrors x for wd < 0 and y for ht > 0, so a
// triangle kept with the SDK's viewport (wd > 0, ht < 0) is culled with ht > 0 and kept with
// wd < 0, as the hardware does.
TEST_CASE("back-face culling through transform with mirrored viewports") {
    std::vector<std::uint8_t> mem1(0x100);
    gx::State s(mem1);
    xff(s, 0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});  // position matrix 0: identity
    xff(s, 0x1020, {1, 0, 1, 0, 1, 0});               // orthographic, pass-through
    std::vector<std::uint32_t> ortho{1};
    s.load_xf(0x1026, ortho);
    bp(s, 0x00, 1u << 14);  // cull back

    // A triangle and the same one wound the other way, in the middle of the screen.
    std::vector<gx::LoadedVertex> tri(3), rev(3);
    const float corners[3][2] = {{0, 0.5f}, {0.5f, -0.5f}, {-0.5f, -0.5f}};
    for (std::size_t i = 0; i < 3; ++i) {
        tri[i].pos[0] = corners[i][0], tri[i].pos[1] = corners[i][1], tri[i].pos[2] = -0.5f;
        rev[2 - i] = tri[i];
    }
    const auto kept_after_transform = [&](const std::vector<gx::LoadedVertex>& v) {
        return gx::assemble(static_cast<std::uint8_t>(Primitive::Triangles), gx::transform(s, v), gx::cull_mode(s))
                   .size() / 3;
    };

    xff(s, 0x101A, {320, -264, 16777215, 662, 606, 16777215});  // the SDK's: wd > 0, ht < 0
    const std::size_t sdk_tri = kept_after_transform(tri), sdk_rev = kept_after_transform(rev);
    CHECK(sdk_tri + sdk_rev == 1);  // exactly one of the two is a back face

    xff(s, 0x101A, {320, 264});  // ht > 0: inverted
    CHECK(kept_after_transform(tri) == sdk_rev);
    CHECK(kept_after_transform(rev) == sdk_tri);

    xff(s, 0x101A, {-320, -264});  // wd < 0: as the SDK's
    CHECK(kept_after_transform(tri) == sdk_tri);
    CHECK(kept_after_transform(rev) == sdk_rev);

    xff(s, 0x101A, {-320, 264});  // both: inverted
    CHECK(kept_after_transform(tri) == sdk_rev);
    CHECK(kept_after_transform(rev) == sdk_tri);
}
