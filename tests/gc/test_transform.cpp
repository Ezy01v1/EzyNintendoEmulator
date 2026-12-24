// XF on the CPU (gc/gx/transform.hpp): expected values worked out by hand from Dolphin's vertex
// shader math (VertexShaderGen.cpp, LightingShaderGen.cpp, VertexShaderManager.cpp).
#include <doctest/doctest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <random>
#include <vector>

#include "gc/gx/gx_state.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"

using namespace ezy::gc;

namespace {
void xf(gx::State& s, std::uint16_t addr, std::initializer_list<std::uint32_t> words) {
    const std::vector<std::uint32_t> v(words);
    s.load_xf(addr, v);
}
void xff(gx::State& s, std::uint16_t addr, std::initializer_list<float> floats) {
    std::vector<std::uint32_t> v;
    for (const float f : floats) v.push_back(std::bit_cast<std::uint32_t>(f));
    s.load_xf(addr, v);
}
// Position/texture matrix `index` (rows of 4 words from index * 4) = identity.
void identity(gx::State& s, unsigned index) {
    xff(s, static_cast<std::uint16_t>(index * 4), {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
}
// The EFB-sized viewport the SDK sets (origin + 342), with the full depth range.
void full_viewport(gx::State& s) { xff(s, 0x101A, {320, -264, 16777215, 662, 606, 16777215}); }
gx::LoadedVertex at(float x, float y, float z) {
    gx::LoadedVertex v;
    v.pos[0] = x, v.pos[1] = y, v.pos[2] = z;
    return v;
}
gx::ClipVertex one(const gx::State& s, const gx::LoadedVertex& v) {
    const auto out = gx::transform(s, std::span<const gx::LoadedVertex>(&v, 1));
    REQUIRE(out.size() == 1);
    return out[0];
}
// Dolphin's pixel centre correction (VertexShaderManager::SetConstants), per axis.
float pcc(float half_size) { return (7.0f / 12.0f - 0.5f) * (2.0f / (2.0f * half_size)); }
constexpr double kEps = 1e-6;
void check_color(const float* c, int r, int g, int b, int a) {
    CHECK(c[0] == doctest::Approx(r / 255.0).epsilon(kEps));
    CHECK(c[1] == doctest::Approx(g / 255.0).epsilon(kEps));
    CHECK(c[2] == doctest::Approx(b / 255.0).epsilon(kEps));
    CHECK(c[3] == doctest::Approx(a / 255.0).epsilon(kEps));
}
}  // namespace

TEST_CASE("position transforms reuse consecutive rows and switch back within a primitive") {
    gx::State s;
    full_viewport(s);
    identity(s, 0);
    xff(s, 12, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
    xff(s, 0x1020, {1, 0, 1, 0, 1, 0});
    xf(s, 0x1026, {1});
    std::vector<gx::LoadedVertex> vertices(4, at(1, 2, 3));
    vertices[1].pos_matrix = vertices[2].pos_matrix = 3;
    vertices[2].pos[0] = 2;
    const auto out = gx::transform(s, vertices);
    REQUIRE(out.size() == 4);
    CHECK(out[0].pos[0] == 1 - pcc(320));
    CHECK(out[1].pos[0] == 18 - pcc(320));
    CHECK(out[1].pos[1] == 46 - pcc(-264));
    CHECK(out[1].pos[2] == 75);
    CHECK(out[2].pos[0] == 19 - pcc(320));
    CHECK(out[3].pos[0] == out[0].pos[0]);
}

TEST_CASE("perspective and orthographic projections match Dolphin's math") {
    gx::State s;
    identity(s, 0);
    full_viewport(s);
    const float px = pcc(320), py = pcc(-264);  // py < 0: ht < 0, y is not mirrored

    SUBCASE("perspective") {
        // p = (2, -3, -4). Clip: x = 1.5*2 + 0.25*-4 = 2, y = 2*-3 + -0.5*-4 = -4,
        // z = -1*-4 + -6 = -2, w = 4 (z/w = -0.5, inside -1..0).
        xff(s, 0x1020, {1.5f, 0.25f, 2.0f, -0.5f, -1.0f, -6.0f});
        xf(s, 0x1026, {0});
        const auto v = one(s, at(2, -3, -4));
        // Direct3D: x' = x - w pcc_x, y' = y - w pcc_y, z' = z + w (zRange >= 0), w.
        CHECK(v.pos[0] == doctest::Approx(2.0f - 4.0f * px).epsilon(kEps));
        CHECK(v.pos[1] == doctest::Approx(-4.0f - 4.0f * py).epsilon(kEps));
        CHECK(v.pos[2] == doctest::Approx(2.0).epsilon(kEps));
        CHECK(v.pos[3] == doctest::Approx(4.0).epsilon(kEps));
        // Depth: (farZ + zRange z/w) / (2^24 - 1) = 0.5 = z'/w.
        CHECK(v.pos[2] / v.pos[3] == doctest::Approx(0.5).epsilon(kEps));
    }
    SUBCASE("orthographic, through position matrix 3") {
        // Matrix 3: x + 10, 2y, z - 1, so p = (12, -6, -5).
        xff(s, 12, {1, 0, 0, 10, 0, 2, 0, 0, 0, 0, 1, -1});
        xff(s, 0x1020, {0.5f, 0.1f, -0.25f, 0.2f, 0.125f, -0.5f});
        xf(s, 0x1026, {1});
        auto in = at(2, -3, -4);
        in.pos_matrix = 3;
        const auto v = one(s, in);
        // x = 0.5*12 + 0.1 = 6.1, y = -0.25*-6 + 0.2 = 1.7, z = 0.125*-5 - 0.5 = -1.125, w = 1.
        CHECK(v.pos[0] == doctest::Approx(6.1f - px).epsilon(kEps));
        CHECK(v.pos[1] == doctest::Approx(1.7f - py).epsilon(kEps));
        CHECK(v.pos[2] == doctest::Approx(-0.125).epsilon(kEps));
        CHECK(v.pos[3] == 1.0f);
    }
    SUBCASE("a negative zRange gives z' = -z; a positive ht mirrors y") {
        xff(s, 0x101A, {320, 264, -16777215, 662, 606, 0});
        xff(s, 0x1020, {1, 0, 1, 0, 1, 0});
        xf(s, 0x1026, {1});
        const auto v = one(s, at(0.5f, 0.25f, -0.75f));
        const float py_pos = pcc(264);  // > 0: sign(-pcc_y) = -1
        CHECK(v.pos[0] == doctest::Approx(0.5f - px).epsilon(kEps));
        CHECK(v.pos[1] == doctest::Approx(-0.25f - py_pos).epsilon(kEps));
        CHECK(v.pos[2] == doctest::Approx(0.75).epsilon(kEps));
    }
}

TEST_CASE("lighting: ambient, diffuse clamp, attenuation") {
    gx::State s;
    identity(s, 0);
    full_viewport(s);
    xff(s, 0x400, {1, 0, 0, 0, 1, 0, 0, 0, 1});  // normal matrix 0
    xf(s, 0x1009, {1});                           // one colour channel
    xf(s, 0x100A, {0x20202000});                  // ambient 0: R G B 0x20, A 0
    xf(s, 0x100C, {0x80FF40FF});                  // material 0: R 0x80, G 0xFF, B 0x40, A 0xFF
    // Light 0: colour R 255 G 128 B 64, cos (1, 0, 0), dist (1, 0, 0), at (0, 0, 4), dir (0, 0, 1).
    xf(s, 0x600, {0, 0, 0, 0xFF804000});
    xff(s, 0x604, {1, 0, 0, 1, 0, 0, 0, 0, 4, 0, 0, 1});
    // Colour 0: material and ambient from registers, lighting on, light 0, spot attenuation.
    constexpr std::uint32_t kLit = 1u << 1 | 1u << 2 | 3u << 9;
    auto v = at(0, 0, 0);
    v.has_normal = true;
    v.normal[2] = 1;

    SUBCASE("clamp, facing the light: ambient + light, then the material") {
        xf(s, 0x100E, {kLit | 2u << 7});
        // ldir = (0,0,1), attn = max(0, 1 + 0 + 0) / 1 = 1, diffuse 1:
        // lacc = (32 + 255, 32 + 128, 32 + 64) -> clamp (255, 160, 96); alpha unlit: 255.
        // out = (mat * (lacc + (lacc >> 7))) >> 8: R (128*256)>>8 = 128, G (255*161)>>8 = 160,
        // B (64*96)>>8 = 24, A (255*256)>>8 = 255.
        check_color(one(s, v).color[0], 128, 160, 24, 255);
    }
    SUBCASE("clamp, facing away: ambient only") {
        xf(s, 0x100E, {kLit | 2u << 7});
        v.normal[2] = -1;
        // lacc = 32: R (128*32)>>8 = 16, G (255*32)>>8 = 31, B (64*32)>>8 = 8.
        check_color(one(s, v).color[0], 16, 31, 8, 255);
    }
    SUBCASE("sign, facing away: the light subtracts") {
        xf(s, 0x100E, {kLit | 1u << 7});
        v.normal[2] = -1;
        // lacc = 32 - (255, 128, 64) -> clamp 0.
        check_color(one(s, v).color[0], 0, 0, 0, 255);
    }
    SUBCASE("distance attenuation") {
        xf(s, 0x100E, {kLit | 2u << 7});
        xf(s, 0x603, {0xC8643200});         // R 200, G 100, B 50
        xff(s, 0x607, {1, 0, 0.0625f});     // k0 + k2 d^2 = 1 + 16/16 = 2: attn 0.5
        // lacc = 32 + (100, 50, 25) = (132, 82, 57): R (128*133)>>8 = 66, G (255*82)>>8 = 81,
        // B (64*57)>>8 = 14.
        check_color(one(s, v).color[0], 66, 81, 14, 255);
    }
    SUBCASE("alpha lit by its ambient register only") {
        xf(s, 0x100E, {kLit | 2u << 7});
        xf(s, 0x1010, {1u << 1});  // alpha: lighting on, no lights, ambient register (A 0)
        check_color(one(s, v).color[0], 128, 160, 24, 0);
    }
    SUBCASE("before any normal is loaded diffuse lighting contributes nothing") {
        xf(s, 0x100E, {kLit | 2u << 7});
        v.has_normal = false;
        check_color(one(s, v).color[0], 16, 31, 8, 255);
    }
    SUBCASE("the undefined diffuse function 3 throws") {
        xf(s, 0x100E, {kLit | 3u << 7});
        CHECK_THROWS_AS(one(s, v), gx::GxError);
    }
}

TEST_CASE("an absent vertex colour reads as Dolphin's missing colour, white") {
    gx::State s;
    identity(s, 0);
    full_viewport(s);
    xf(s, 0x1009, {2});
    xf(s, 0x100E, {1, 1, 1, 1});  // colour and alpha 0/1: material from the vertex, unlit
    constexpr std::uint32_t kC0 = 0x80402010, kC1 = 0x11223344;  // 0xAABBGGRR

    SUBCASE("no colours: both channels white") {
        const auto out = one(s, at(0, 0, 0));
        check_color(out.color[0], 255, 255, 255, 255);
        check_color(out.color[1], 255, 255, 255, 255);
    }
    SUBCASE("only colour 1: it feeds channel 0, channel 1 is white (VertexShaderGen)") {
        auto v = at(0, 0, 0);
        v.color[0] = 0xFFFFFFFF, v.color[1] = kC0, v.color_count = 2, v.color_mask = 2;
        const auto out = one(s, v);
        check_color(out.color[0], 0x10, 0x20, 0x40, 0x80);
        check_color(out.color[1], 255, 255, 255, 255);
    }
    SUBCASE("both colours, each to its channel; numColorChans 1 zeroes channel 1, 0 both") {
        auto v = at(0, 0, 0);
        v.color[0] = kC0, v.color[1] = kC1, v.color_count = 2, v.color_mask = 3;
        auto out = one(s, v);
        check_color(out.color[0], 0x10, 0x20, 0x40, 0x80);
        check_color(out.color[1], 0x44, 0x33, 0x22, 0x11);
        xf(s, 0x1009, {1});
        out = one(s, v);
        check_color(out.color[0], 0x10, 0x20, 0x40, 0x80);
        check_color(out.color[1], 0, 0, 0, 0);
        xf(s, 0x1009, {0});
        out = one(s, v);
        check_color(out.color[0], 0, 0, 0, 0);
    }
    SUBCASE("an ambient source of 'vertex' with no colour is white too") {
        xf(s, 0x100E, {1u << 1 | 1u << 6});  // material register (0), lit, ambient from the vertex
        xf(s, 0x100C, {0x80808080});
        // mat 128, lacc 255 (white): (128 * 256) >> 8 = 128.
        check_color(one(s, at(0, 0, 0)).color[0], 128, 128, 128, 255);
    }
}

TEST_CASE("texgen from position, normal and color with post matrix") {
    gx::State s;
    identity(s, 0);
    full_viewport(s);
    xf(s, 0x1009, {1});
    xf(s, 0x100E, {1});
    xf(s, 0x1010, {1});
    xf(s, 0x103F, {4});
    xf(s, 0x1012, {1});  // dual texture transform
    xf(s, 0x1040, {
                      1u << 1 | 1u << 2,  // 0: regular, 3x4, ABC1, from the position
                      1u << 7,            // 1: regular, 2x4, AB11, from the normal
                      2u << 4 | 2u << 7,  // 2: colour 0
                      5u << 7,            // 3: regular, 2x4, from texture coordinate 0
                  });
    xf(s, 0x1050, {0, 3u | 1u << 8, 0, 6});  // post rows 0, 3 (normalized), -, 6
    xff(s, 24, {1, 0, 0, 0.5f, 0, 1, 0, 0.25f, 0, 0, 1, 0});  // texture matrix 6
    identity(s, 9);
    xff(s, 0x500, {2, 0, 0, 1, 0, 2, 0, 0, 0, 0, 1, 0});       // post matrix 0
    xff(s, 0x50C, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});       // post matrix 3
    xff(s, 0x518, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0});       // post matrix 6: z = 0

    auto v = at(2, -3, 4);
    v.has_normal = true;
    v.normal[0] = 0.6f, v.normal[1] = 0.8f;
    v.color[0] = 0xFF006633, v.color_count = 1, v.color_mask = 1;  // R 0x33 = 0.2, G 0x66 = 0.4
    v.tex[0][0] = 3, v.tex[0][1] = -0.5f, v.tex_count = 1;
    v.tex_matrix[0] = 6, v.tex_matrix[1] = 9, v.tex_matrix[3] = 9;
    const auto out = one(s, v);
    const auto check3 = [](const float* t, double a, double b, double c) {
        CHECK(t[0] == doctest::Approx(a).epsilon(kEps));
        CHECK(t[1] == doctest::Approx(b).epsilon(kEps));
        CHECK(t[2] == doctest::Approx(c).epsilon(kEps));
    };
    // 0: (2, -3, 4, 1) * matrix 6 = (2.5, -2.75, 4); post 0 = (2*2.5 + 1, 2*-2.75, 4).
    check3(out.tex[0], 6.0, -5.5, 4.0);
    // 1: (0.6, 0.8, 1, 1) * identity 2x4 = (0.6, 0.8, 1); normalized (/ sqrt 2); post identity.
    const double r2 = std::sqrt(2.0);
    check3(out.tex[1], 0.6 / r2, 0.8 / r2, 1.0 / r2);
    // 2: colour 0's lit r, g, then 1: (51*256 >> 8) / 255 = 0.2, 0.4.
    check3(out.tex[2], 0.2, 0.4, 1.0);
    // 3: (3, -0.5, 1); post 6 makes z 0, so xy = clamp(xy / 2, -1, 1) = (1, -0.25).
    check3(out.tex[3], 1.0, -0.25, 0.0);
    for (int i = 4; i < 8; ++i) check3(out.tex[i], 0, 0, 0);

    SUBCASE("without dual texture transform the post matrices are not used") {
        xf(s, 0x1012, {0});
        const auto o = one(s, v);
        check3(o.tex[0], 2.5, -2.75, 4.0);
        check3(o.tex[3], 3.0, -0.5, 1.0);
    }
    SUBCASE("the generator count cannot exceed the eight texture coordinates") {
        xf(s, 0x103F, {9});
        CHECK_THROWS_AS(one(s, v), gx::GxError);
    }
}

TEST_CASE("texgen from the tangent and the binormal, and emboss towards a light") {
    gx::State s;
    identity(s, 0);
    full_viewport(s);
    xff(s, 0x400, {1, 0, 0, 0, 1, 0, 0, 0, 1});
    xff(s, 0x603 + 16 * 2 + 7, {1, 2, 9});  // light 2, straight in front of the vertex along z
    auto v = at(1, 2, 4);
    v.has_normal = true;
    v.tangent[0] = 0.5f, v.tangent[2] = 0.25f;
    v.binormal[1] = 3.0f, v.binormal[2] = -0.5f;
    v.tex[0][0] = 0.125f, v.tex[0][1] = 0.75f;
    xf(s, 0x103F, {4});
    xf(s, 0x1040, {
                      5u << 7,                       // texture coordinate 0
                      1u << 4 | 0u << 12 | 2u << 15,  // emboss: from the first, light 2
                      1u << 2 | 3u << 7,             // tangent
                      1u << 2 | 4u << 7,             // binormal
                  });
    const auto check = [](const float* t, float x, float y, float z) {
        CHECK(t[0] == doctest::Approx(x));
        CHECK(t[1] == doctest::Approx(y));
        CHECK(t[2] == doctest::Approx(z));
    };
    const auto o = one(s, v);
    check(o.tex[0], 0.125f, 0.75f, 1.0f);
    check(o.tex[1], 0.125f + 0.25f, 0.75f - 0.5f, 1.0f);
    check(o.tex[2], 0.5f, 0.0f, 1.0f);
    check(o.tex[3], 0.0f, 3.0f, 1.0f);
}

TEST_CASE("the vector transform gives the scalar one's bits") {
    std::mt19937 random(3);
    const auto number = [&]() -> float {
        switch (random() % 24) {
            case 0: return 0.0f;
            case 1: return -0.0f;
            case 2: return std::bit_cast<float>(static_cast<std::uint32_t>(random()));
            default: return static_cast<float>(static_cast<int>(random() % 4001) - 2000) / static_cast<float>(1 + random() % 1000);
        }
    };
    std::vector<gx::ClipVertex> fast, slow;
    for (int round = 0; round < 4000; ++round) {
        gx::State s;
        std::vector<float> words(0x100);
        for (const auto [from, count] : {std::pair{0, 0x100}, {0x400, 0x60}, {0x500, 0x100}}) {
            for (int i = 0; i < count; ++i) words[static_cast<std::size_t>(i)] = number();
            for (int i = 0; i < count; i += 16)
                s.load_xf(static_cast<std::uint16_t>(from + i),
                          std::bit_cast<std::array<std::uint32_t, 16>>(*reinterpret_cast<std::array<float, 16>*>(&words[static_cast<std::size_t>(i)])));
        }
        for (std::uint16_t i = 0; i < 8; ++i) {
            const auto at = static_cast<std::uint16_t>(0x603 + 16 * i);
            xf(s, at, {static_cast<std::uint32_t>(random())});
            for (std::uint16_t k = 1; k < 13; ++k) xff(s, static_cast<std::uint16_t>(at + k), {number()});
        }
        full_viewport(s);
        if (round % 3 == 0) xff(s, 0x101A, {number(), number(), number()});
        xff(s, 0x1020, {number(), number(), number(), number(), number(), number()});
        xf(s, 0x1026, {static_cast<std::uint32_t>(random() % 2)});
        xf(s, 0x1009, {static_cast<std::uint32_t>(random() % 3), static_cast<std::uint32_t>(random()), static_cast<std::uint32_t>(random()),
                       static_cast<std::uint32_t>(random()), static_cast<std::uint32_t>(random())});
        for (std::uint16_t i = 0; i < 4; ++i) {
            auto control = static_cast<std::uint32_t>(random() & 0x7FFF);
            if ((control >> 7 & 3) == 3) control &= ~0x100u;  // no diffuse function 3
            xf(s, static_cast<std::uint16_t>(0x100E + i), {control});
        }
        const auto generators = static_cast<std::uint32_t>(random() % 9);
        xf(s, 0x103F, {generators});
        xf(s, 0x1012, {static_cast<std::uint32_t>(random() % 2)});
        for (std::uint16_t i = 0; i < 8; ++i) {
            constexpr std::uint32_t kRows[]{0, 1, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
            const std::uint32_t type = random() % 4 ? 0 : 1 + random() % 3;
            xf(s, static_cast<std::uint16_t>(0x1040 + i), {static_cast<std::uint32_t>(random() % 4) << 1 | type << 4 | kRows[random() % 12] << 7 | static_cast<std::uint32_t>(random() % 64) << 12});
            xf(s, static_cast<std::uint16_t>(0x1050 + i), {static_cast<std::uint32_t>(random() % 64) | static_cast<std::uint32_t>(random() % 2) << 8});
        }
        if (random() % 2) s.set_last_normal({number(), number(), number()});
        std::vector<gx::LoadedVertex> vertices(random() % 20);
        const bool normals = random() % 2 != 0;
        const auto mask = static_cast<std::uint8_t>(random() % 4);
        for (auto& v : vertices) {
            for (auto* field : {v.pos, v.normal, v.tangent, v.binormal}) for (int k = 0; k < 3; ++k) field[k] = number();
            for (auto& t : v.tex) t[0] = number(), t[1] = number();
            for (auto& c : v.color) c = random();
            v.pos_matrix = static_cast<std::uint8_t>(random() % 64);
            for (auto& m : v.tex_matrix) m = static_cast<std::uint8_t>(random() % 64);
            v.has_normal = normals;
            v.color_mask = mask;
        }
        fast = gx::transform(s, vertices, std::move(fast));
        slow = gx::transform_scalar(s, vertices, std::move(slow));
        REQUIRE(fast.size() == slow.size());
        // The payload and sign of a NaN depend on the order of the operands.
        const auto same = [](float a, float b) {
            return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b) || (std::isnan(a) && std::isnan(b));
        };
        for (std::size_t i = 0; i < fast.size(); ++i) {
            const auto a = std::bit_cast<std::array<float, sizeof(gx::ClipVertex) / 4>>(fast[i]);
            const auto b = std::bit_cast<std::array<float, sizeof(gx::ClipVertex) / 4>>(slow[i]);
            for (std::size_t k = 0; k < a.size(); ++k) {
                INFO("round " << round << " vertex " << i << " float " << k << ": " << a[k] << " " << b[k]);
                REQUIRE(same(a[k], b[k]));
            }
        }
    }
}
