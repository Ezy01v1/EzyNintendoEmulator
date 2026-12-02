#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

#include "gc/gekko/gekko.hpp"
#include "gc/gx/gx_state.hpp"

using namespace ezy::gc;
using gx::GxError;
using gx::State;

namespace {
std::uint32_t f(float v) { return std::bit_cast<std::uint32_t>(v); }

// The register or address a GxError carries.
template <typename Fn>
std::uint32_t error_of(Fn&& fn) {
    try {
        fn();
    } catch (const GxError& e) {
        return e.word_or_address;
    }
    CHECK_MESSAGE(false, "no GxError");
    return 0xFFFFFFFF;
}
}  // namespace

TEST_CASE("XF loads fill matrices, viewport and projection") {
    State s;

    SUBCASE("matrices") {
        std::vector<std::uint32_t> m;
        for (int i = 1; i <= 12; ++i) m.push_back(f(static_cast<float>(i)));
        s.load_xf(0x0014, m);  // position matrix 5 (rows of 4 words)
        const auto pm = s.position_matrix(5);
        for (int i = 0; i < 12; ++i) CHECK(pm[static_cast<std::size_t>(i)] == static_cast<float>(i + 1));
        CHECK(s.xf(0x0014) == f(1.0f));
        CHECK(s.xf_float(0x001F) == 12.0f);

        s.load_xf(0x0406, std::span(m).first(9));  // normal matrix 2 (3 words a row)
        const auto nm = s.normal_matrix(2);
        CHECK(nm[0] == 1.0f);
        CHECK(nm[8] == 9.0f);

        s.load_xf(0x0504, m);  // post matrix 1
        CHECK(s.post_matrix(1)[11] == 12.0f);

        s.load_xf(0x0600, m);  // light 0's words: stored raw
        CHECK(s.xf(0x060B) == f(12.0f));
    }

    SUBCASE("viewport and projection") {
        const std::uint32_t vp[6] = {f(320), f(-240), f(16777215), f(662), f(582), f(16777215)};
        s.load_xf(0x101A, vp);
        const auto v = s.viewport();
        CHECK(v.wd == 320.0f);
        CHECK(v.ht == -240.0f);
        CHECK(v.z_range == 16777215.0f);
        CHECK(v.x_orig == 662.0f);
        CHECK(v.y_orig == 582.0f);
        CHECK(v.far_z == 16777215.0f);

        const std::uint32_t pr[7] = {f(1.5f), f(0), f(2.0f), f(0), f(-1.0f), f(-2.0f), 1};
        s.load_xf(0x1020, pr);
        const auto p = s.projection();
        CHECK(p.raw[0] == 1.5f);
        CHECK(p.raw[5] == -2.0f);
        CHECK(p.orthographic);
    }

    SUBCASE("color channels, texgen and matrix indices") {
        const std::uint32_t lit = 1u | 1u << 1 | 5u << 2 | 1u << 6 | 2u << 7 | 1u << 9 | 0xAu << 11;
        const std::uint32_t chans[9] = {2, 0x11223344, 0x55667788, 0x99AABBCC, 0xDDEEFF00, lit, 0, 0, lit};
        s.load_xf(0x1009, chans);
        CHECK(s.num_color_channels() == 2);
        CHECK(s.ambient_color(0) == 0x11223344);
        CHECK(s.ambient_color(1) == 0x55667788);
        CHECK(s.material_color(0) == 0x99AABBCC);
        CHECK(s.material_color(1) == 0xDDEEFF00);
        const auto c0 = s.color_channel(0);
        CHECK(c0.mat_from_vertex);
        CHECK(c0.lighting);
        CHECK(c0.amb_from_vertex);
        CHECK(c0.diffuse_func == 2);
        CHECK(c0.atten_func == 1);
        CHECK(c0.light_mask == 0xA5);
        CHECK_FALSE(s.color_channel(1).lighting);
        CHECK(s.alpha_channel(1).light_mask == 0xA5);

        const std::uint32_t one = 1;
        s.load_xf(0x1012, std::span(&one, 1));
        CHECK(s.dual_tex());

        const std::uint32_t info = 1u << 1 | 1u << 2 | 1u << 4 | 5u << 7 | 2u << 12 | 3u << 15;
        const std::uint32_t gens[3] = {3, 0, info};
        s.load_xf(0x103F, gens);
        CHECK(s.num_tex_gens() == 3);
        const auto t1 = s.tex_gen(1);
        CHECK(t1.stq);
        CHECK(t1.abc1);
        CHECK(t1.type == 1);
        CHECK(t1.source_row == 5);
        CHECK(t1.emboss_source == 2);
        CHECK(t1.emboss_light == 3);
        const std::uint32_t post = 0x3D | 1u << 8;
        s.load_xf(0x1052, std::span(&post, 1));
        CHECK(s.post_tex_gen(2).index == 0x3D);
        CHECK(s.post_tex_gen(2).normalize);

        const std::uint32_t ind[2] = {0x12345678, 0x00ABCDEF};
        s.load_xf(0x1018, ind);
        CHECK(s.xf_matrix_index_a() == 0x12345678);
        CHECK(s.xf_matrix_index_b() == 0x00ABCDEF);
    }

    SUBCASE("an address that is not XF memory or a register stops with the address") {
        const std::uint32_t w[4] = {1, 2, 3, 4};
        const std::uint16_t bad[] = {0x0100, 0x03FF, 0x0460, 0x04FF, 0x0680, 0x0FFF, 0x1007, 0x1013,
                                     0x1017, 0x1027, 0x103E, 0x1048, 0x104F, 0x1058, 0x2000, 0xFFFF};
        for (const std::uint16_t a : bad) {
            CAPTURE(a);
            CHECK(error_of([&] { s.load_xf(a, std::span(w).first(1)); }) == a);
        }
        // A load is all or nothing: the first word is valid, the third is not.
        CHECK(error_of([&] { s.load_xf(0x00FE, w); }) == 0x0100);
        CHECK(s.xf(0x00FE) == 0);
        // Ranges that run from one valid block into the next are fine.
        s.load_xf(0x05FE, w);
        CHECK(s.xf(0x0601) == 4);
        s.load_xf(0x1054, w);
        CHECK(s.xf(0x1057) == 4);
    }

    SUBCASE("LOAD_INDX copies from the XF arrays (CP arrays 12-15) into XF memory") {
        std::vector<std::uint8_t> ram(0x01800000, 0);
        State m(ram);
        m.load_cp(0xAC, 0x80010000);  // XF_A base (masked to 0x10000)
        m.load_cp(0xBC, 0x30);        // stride 48
        for (std::uint32_t i = 0; i < 12; ++i) {
            const std::uint32_t v = f(static_cast<float>(i) + 0.5f);
            const std::uint32_t at = 0x10000 + 3 * 0x30 + 4 * i;
            ram[at] = static_cast<std::uint8_t>(v >> 24);
            ram[at + 1] = static_cast<std::uint8_t>(v >> 16);
            ram[at + 2] = static_cast<std::uint8_t>(v >> 8);
            ram[at + 3] = static_cast<std::uint8_t>(v);
        }
        // index 3 (bits 16-31), 12 words (size - 1 in bits 12-15), XF address 0x10 (bits 0-11).
        m.load_indexed(0, 3u << 16 | 11u << 12 | 0x010);
        CHECK(m.position_matrix(4)[0] == 0.5f);
        CHECK(m.position_matrix(4)[11] == 11.5f);
        // LOAD_INDX_D uses array 15.
        m.load_cp(0xAF, 0x20000);
        m.load_cp(0xBF, 0);
        ram[0x20003] = 0x77;
        m.load_indexed(3, 0u << 16 | 0u << 12 | 0x603);
        CHECK(m.xf(0x0603) == 0x77);
        // Outside MEM1, or to an address that is not XF memory: stops.
        m.load_cp(0xAD, 0x017FFFFC);
        m.load_cp(0xBD, 4);
        CHECK_THROWS_AS(m.load_indexed(1, 1u << 16 | 0x400), GxError);
        CHECK(error_of([&] { m.load_indexed(0, 0x100); }) == 0x100);
    }
}

TEST_CASE("an unmodelled BP register stops with its address") {
    State s;
    // Not registers in Dolphin's BPWritten (it warns "Unknown BP opcode" for these).
    std::vector<unsigned> unknown = {0x05, 0x4C, 0x9C, 0x9D, 0x9E, 0x9F, 0xBC, 0xBD, 0xBE, 0xBF, 0xFF};
    for (unsigned reg = 0x5A; reg <= 0x5F; ++reg) unknown.push_back(reg);
    for (unsigned reg = 0x6A; reg <= 0x7F; ++reg) unknown.push_back(reg);
    for (const unsigned reg : unknown) {
        CAPTURE(reg);
        CHECK(error_of([&] { s.load_bp(reg << 24 | 0x123456); }) == reg);
        CHECK(s.bp(static_cast<std::uint8_t>(reg)) == 0);
    }
    // Every other register is stored (24 bits).
    for (unsigned reg = 0; reg < 256; ++reg) {
        if (reg == 0xFE || std::find(unknown.begin(), unknown.end(), reg) != unknown.end()) continue;
        CAPTURE(reg);
        const unsigned value = reg == 0x63 || reg == 0x65 ? 0u : 0x123456u;
        s.load_bp(reg << 24 | value);
        CHECK(s.bp(static_cast<std::uint8_t>(reg)) == value);
    }
    CHECK(error_of([&] { s.load_bp(0x63000001); }) == 0x63);
    CHECK(error_of([&] { s.load_bp(0x65000400); }) == 0x65);
    // The BP mask (0xFE) applies to the next load only (Dolphin's LoadBPReg).
    CHECK(s.bp(0xFE) == 0xFFFFFF);
    s.load_bp(0xFEu << 24 | 0x0000FF);
    s.load_bp(0x47u << 24 | 0xABCDEF);
    CHECK(s.bp(0x47) == 0x1234EF);
    CHECK(s.bp(0xFE) == 0xFFFFFF);
    s.load_bp(0x47u << 24 | 0xABCDEF);
    CHECK(s.bp(0x47) == 0xABCDEF);

    // A GxError is a BusError: the machine rethrows it with the PC, keeping the register.
    static_assert(std::is_base_of_v<BusError, GxError>);
    try {
        s.load_bp(0x4Cu << 24);
        FAIL("no GxError");
    } catch (const BusError& e) {
        const BusError at_pc(e, 0x80123456);
        CHECK(at_pc.pc_known);
        CHECK(at_pc.pc == 0x80123456);
        CHECK(at_pc.word_or_address == 0x4C);
        CHECK(std::string(at_pc.what()).find("0x4C") != std::string::npos);
    }
}

TEST_CASE("CP loads store the vertex formats, array bases and strides; unknown CP registers stop") {
    State s;
    s.load_cp(0x50, 0x1FFFF);
    s.load_cp(0x60, 0xABCD);
    s.load_cp(0x73, 0x11111111);
    s.load_cp(0x83, 0x22222222);
    s.load_cp(0x93, 0x33333333);
    s.load_cp(0x7A, 0x44444444);  // 0x78-0x7F: group reg & 7, as Dolphin (with a warning)
    CHECK(s.vertex_format().vcd_lo == 0x1FFFF);
    CHECK(s.vertex_format().vcd_hi == 0xABCD);
    CHECK(s.vertex_format().vat_a[3] == 0x11111111);
    CHECK(s.vertex_format().vat_b[3] == 0x22222222);
    CHECK(s.vertex_format().vat_c[3] == 0x33333333);
    CHECK(s.vertex_format().vat_a[2] == 0x44444444);
    s.load_cp(0x30, 0x0BADF00D);
    s.load_cp(0x40, 0x00C0FFEE);
    CHECK(s.cp_matrix_index_a() == 0x0BADF00D);
    CHECK(s.cp_matrix_index_b() == 0x00C0FFEE);
    for (unsigned i = 0; i < 16; ++i) {
        s.load_cp(static_cast<std::uint8_t>(0xA0 + i), 0xC0000000 | (i << 20));
        s.load_cp(static_cast<std::uint8_t>(0xB0 + i), 0x100 | i);
        CHECK(s.array_base(i) == (i << 20));  // 0x03FFFFFF: the GameCube's physical mask
        CHECK(s.array_stride(i) == i);        // 8 bits
    }
    s.load_cp(0x00, 1);  // performance-metric commands: accepted, no effect
    s.load_cp(0x10, 1);
    s.load_cp(0x20, 0);
    for (unsigned reg = 0xC0; reg < 0x100; reg += 0x0F) {
        CAPTURE(reg);
        CHECK(error_of([&] { s.load_cp(static_cast<std::uint8_t>(reg), 0); }) == reg);
    }
}
