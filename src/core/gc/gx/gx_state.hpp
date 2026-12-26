#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "gc/gekko/gekko.hpp"
#include "gc/gx_vertex.hpp"

namespace ezy::gc::gx {

// A GX register or address the emulator does not model (or that does not exist), or a GX
// access that cannot be done (an indexed read outside MEM1). word_or_address is the CP or BP
// register, the XF address, or the MEM1 address. It is a BusError, so it reaches the runner
// the same way: Gekko::step() and GameCube::step() catch BusError and throw it again with the
// executing instruction's PC (the FIFO runs synchronously inside the store to the pipe or the
// CP register write that fed it).
struct GxError : BusError {
    GxError(const std::string& detail, std::uint32_t register_or_address) : BusError(detail, register_or_address) {}
};

// CP array numbers (Dolphin's CPArray): the vertex attribute arrays, then the four that
// LOAD_INDX_A..D read for XF.
namespace array {
inline constexpr unsigned kPosition = 0, kNormal = 1, kColor0 = 2, kTexCoord0 = 4, kXfA = 12, kCount = 16;
}

// XF's viewport (0x101A-0x101F) and projection (0x1020-0x1026), Dolphin's Viewport/Projection.
struct Viewport {
    float wd, ht, z_range, x_orig, y_orig, far_z;
};
struct Projection {
    std::array<float, 6> raw;
    bool orthographic;  // 0x1026 bit 0 (ProjectionType)
};
// XF's color and alpha channel controls (0x100E-0x1011), Dolphin's LitChannel.
struct LitChannel {
    bool mat_from_vertex;        // bit 0 matsource
    bool lighting;               // bit 1 enablelighting
    std::uint8_t light_mask;     // bits 2-5 (lights 0-3) and 11-14 (lights 4-7), not gated by `lighting`
    bool amb_from_vertex;        // bit 6 ambsource
    std::uint8_t diffuse_func;   // bits 7-8: none, sign, clamp
    std::uint8_t atten_func;     // bits 9-10: none, spec, dir, spot
};
// XF's texture coordinate generation (0x1040-0x1047), Dolphin's TexMtxInfo.
struct TexGen {
    bool stq;                     // bit 1 projection: 3x4 matrix (else 2x4)
    bool abc1;                    // bit 2 inputform (else AB11)
    std::uint8_t type;            // bits 4-6: regular, emboss, color0, color1
    std::uint8_t source_row;      // bits 7-11: geom, normal, colors, binormal T/B, tex0-7
    std::uint8_t emboss_source;   // bits 12-14
    std::uint8_t emboss_light;    // bits 15-17
};
// XF's dual-transform post matrices (0x1050-0x1057), Dolphin's PostMtxInfo.
struct PostTexGen {
    std::uint8_t index;  // bits 0-5: base row of the post matrix
    bool normalize;      // bit 8
};

// The GX register files the FIFO loads (design, "Piezas": Estado GX): CP (vertex formats, array
// bases and strides, matrix indices), XF (memory and registers) and BP. Sources: Dolphin master,
// VideoCommon/CPMemory.h/.cpp (CPState::LoadCPReg), XFMemory.h, XFStructs.cpp (LoadXFReg,
// LoadIndexedXF, XFRegWritten), BPMemory.h, BPStructs.cpp (LoadBPReg, BPWritten),
// OpcodeDecoding.h (LOAD_INDX), read 2026-11-28.
//
// Nothing here has side effects: the FIFO runs the BP side effects (PE token and finish, the
// EFB copy) and hands them to its sinks. Every register below is stored; those that no later
// task reads yet are "accepted, stored". An access to something that is not a register throws
// GxError naming it, and leaves the state as it was.
//
// CP (LOAD_CP_REG; by the high nibble, as LoadCPReg):
//   0x00/0x10/0x20 performance-metric commands: accepted, no effect (Dolphin only logs them).
//   0x30 MATINDEX_A, 0x40 MATINDEX_B: stored. 0x50 VCD_LO, 0x60 VCD_HI: stored (Dolphin also
//   takes 0x51-0x5F / 0x61-0x6F, with a warning). 0x70/0x80/0x90 VAT A/B/C: group = reg & 7
//   (0x78-0x7F too, as Dolphin). 0xA0-0xAF array bases & 0x03FFFFFF (GetPhysicalAddressMask on
//   the GameCube), 0xB0-0xBF strides & 0xFF. 0xC0-0xFF: not registers, throw.
// XF memory, 0x0000-0x0FFF (LoadXFReg / LoadIndexedXF): position and texture matrices
//   0x000-0x0FF, normal matrices 0x400-0x45F, post matrices 0x500-0x5FF, lights 0x600-0x67F
//   (8 x 16 words, XFMEM_LIGHTS_END). The rest (Dolphin's unk0/unk1/unk2) throws.
// XF registers, 0x1000-0x1057 (XFMemReg), all stored: 0x1000 error, 0x1001 diag, 0x1002/0x1003
//   state, 0x1004 clock, 0x1006 GP metric (accepted, stored: Dolphin "not implemented"), 0x1005
//   clip disable, 0x1008 VTXSPECS (accepted, stored), 0x1009 numChan, 0x100A-B ambient, 0x100C-D
//   material, 0x100E-F color, 0x1010-11 alpha, 0x1012 dual tex, 0x1018-0x1019 MATRIXINDA/B,
//   0x101A-0x101F viewport, 0x1020-0x1026 projection, 0x103F numTexGens, 0x1040-0x1047 texgen,
//   0x1050-0x1057 post texgen. Throw: 0x1007, 0x1013-0x1017 and 0x1027-0x103E (XFRegWritten's
//   "Unknown XF Reg" cases), 0x1048-0x104F (XFRegWritten has its own case for them, "Possible
//   Normal Mtx XF reg?", that only logs: not modelled here), and anything from 0x1058 up
//   (Dolphin drops it with a warning).
//   A LOAD_XF_REG is checked whole before any word is written. Deviation: Dolphin writes the
//   valid part of a load that runs off the end; here it stops.
// LOAD_INDX_A..D (OpcodeDecoding.h): array 12 + which; the word's bits 16-31 are the index,
//   12-15 the word count - 1, 0-11 the XF address. It copies count words from MEM1 at
//   base + index * stride. Outside MEM1 throws GxError with the address.
// BP (LoadBPReg): new = (old & ~mask) | (value & mask), with the mask (0xFE) back to 0xFFFFFF
//   after any load but one of 0xFE itself. Stored: every register BPWritten handles, the BPMEM_*
//   of BPMemory.h. Not registers, throw: 0x05, 0x4C, 0x5A-0x5F, 0x6A-0x7F, the UNKNOWN slot of
//   each texture unit (0x9C-0x9F, 0xBC-0xBF: TexUnitAddress register 7) and 0xFF; BPWritten
//   reaches "Unknown BP opcode" for those. Deviation (deliberate): such a register throws on
//   any load, even one that leaves the stored value unchanged; Dolphin only warns, and only
//   when the value changes.
class State {
public:
    static constexpr std::uint32_t kXfSize = 0x1058;  // XFMEM_REGISTERS_END, in words

    // Guest memory for indexed XF loads and texture reads.
    explicit State(std::span<const std::uint8_t> mem1 = {});
    [[nodiscard]] std::span<const std::uint8_t> mem1() const { return mem1_; }
    // The bits of an address that reach the memory: 26 on the GameCube, 29 on the Wii.
    [[nodiscard]] static constexpr std::uint32_t address_mask(std::size_t memory) {
        return memory > 0x04000000 ? 0x1FFFFFFF : 0x03FFFFFF;
    }
    // Of the address of a texture or of a palette.
    [[nodiscard]] std::uint32_t texture_mask() const { return address_mask(mem1_.size()) & (mem1_.size() > 0x04000000 ? ~0u : 0x01FFFFFF); }
    void set_mem1(std::span<const std::uint8_t> mem1) { mem1_ = mem1; }
    // What load_batch() and transform() need, for other threads. No TLUT or MEM1 span.
    void copy_vertex_state_from(const State& source) {
        vertex_ = source.vertex_;
        array_base_ = source.array_base_;
        array_stride_ = source.array_stride_;
        // Skip the reserved holes. These are the only writable windows in is_xf_address.
        const auto copy = [&](unsigned first, unsigned end) {
            std::copy(source.xf_.begin() + first, source.xf_.begin() + end, xf_.begin() + first);
        };
        copy(0, 0x100);
        copy(0x400, 0x460);
        copy(0x500, 0x680);
        copy(0x1000, kXfSize);
        last_normal_ = source.last_normal_;
    }

    // Differs whenever a register or XF memory does, also after a palette load: draws with the
    // same version have the same state. Not the last normal, nor MEM1.
    [[nodiscard]] std::uint64_t version() const { return version_; }

    void load_cp(std::uint8_t reg, std::uint32_t value);
    void load_xf(std::uint16_t addr, std::span<const std::uint32_t> values);
    void load_indexed(int which, std::uint32_t word);  // which: 0..3 = LOAD_INDX_A..D
    void load_bp(std::uint32_t word);                  // register in bits 24-31, value in 0-23

    // CP.
    [[nodiscard]] const VertexFormat& vertex_format() const { return vertex_; }
    [[nodiscard]] std::uint32_t array_base(unsigned array) const { return array_base_[array & 15]; }
    [[nodiscard]] std::uint32_t array_stride(unsigned array) const { return array_stride_[array & 15]; }
    [[nodiscard]] std::uint32_t cp_matrix_index_a() const { return cp_matrix_index_[0]; }
    [[nodiscard]] std::uint32_t cp_matrix_index_b() const { return cp_matrix_index_[1]; }

    // Raw normal from the vertex stream, retained across draws for XF lighting.
    void set_last_normal(std::array<float, 3> normal) { last_normal_ = normal; }
    [[nodiscard]] const std::array<float, 3>& last_normal() const { return last_normal_; }

    // XF: any address below kXfSize, raw or as a float.
    [[nodiscard]] std::uint32_t xf(std::uint16_t addr) const { return addr < kXfSize ? xf_[addr] : 0; }
    [[nodiscard]] float xf_float(std::uint16_t addr) const;
    // All of it, kXfSize words.
    [[nodiscard]] const std::uint32_t* xf_words() const { return xf_.data(); }
    // A 3x4 position/texture matrix (rows of 4 words from index * 4), a 3x3 normal matrix
    // (from 0x400 + index * 3) and a 3x4 post matrix (from 0x500 + index * 4), row-major. The
    // index is the XF/vertex matrix index (6 bits; 5 for normals, as Dolphin's & 31).
    [[nodiscard]] std::array<float, 12> position_matrix(unsigned index) const;
    [[nodiscard]] std::array<float, 9> normal_matrix(unsigned index) const;
    [[nodiscard]] std::array<float, 12> post_matrix(unsigned index) const;
    [[nodiscard]] Viewport viewport() const;
    [[nodiscard]] Projection projection() const;
    [[nodiscard]] unsigned num_color_channels() const { return xf_[0x1009] & 3; }
    [[nodiscard]] std::uint32_t ambient_color(unsigned channel) const { return xf_[0x100A + (channel & 1)]; }
    [[nodiscard]] std::uint32_t material_color(unsigned channel) const { return xf_[0x100C + (channel & 1)]; }
    [[nodiscard]] LitChannel color_channel(unsigned channel) const;
    [[nodiscard]] LitChannel alpha_channel(unsigned channel) const;
    [[nodiscard]] bool dual_tex() const { return (xf_[0x1012] & 1) != 0; }
    [[nodiscard]] unsigned num_tex_gens() const { return xf_[0x103F] & 15; }
    [[nodiscard]] TexGen tex_gen(unsigned i) const;
    [[nodiscard]] PostTexGen post_tex_gen(unsigned i) const;
    [[nodiscard]] std::uint32_t xf_matrix_index_a() const { return xf_[0x1018]; }
    [[nodiscard]] std::uint32_t xf_matrix_index_b() const { return xf_[0x1019]; }

    // BP: the 24-bit stored value.
    [[nodiscard]] std::uint32_t bp(std::uint8_t reg) const { return bp_[reg]; }
    [[nodiscard]] std::uint32_t texture_register(unsigned base, unsigned unit) const {
        return bp(static_cast<std::uint8_t>(base + (unit & 3) + ((unit & 4) << 3)));
    }
    [[nodiscard]] std::uint32_t tev_order(unsigned stage) const {
        return (bp(static_cast<std::uint8_t>(0x28 + stage / 2)) >> (12 * (stage % 2))) & 0xFFF;
    }
    [[nodiscard]] std::span<const std::uint16_t> palette(std::size_t offset, std::size_t entries) const;
    // The TEV colour registers (prev, c0, c1, c2) and konst colours K0-K3, RGBA, signed 11-bit.
    // BP 0xE0 + 2i (RA: red bits 0-10, alpha 12-22) and 0xE1 + 2i (BG: blue 0-10, green 12-22)
    // set two channels of register i, of the konst colour when bit 23 is set (BPStructs.cpp
    // BPMEM_TEV_COLOR_RA/BG: the hardware keeps both sets behind the same addresses).
    using TevRegisters = std::array<std::array<std::int32_t, 4>, 4>;
    [[nodiscard]] const TevRegisters& tev_colors() const { return tev_colors_; }
    [[nodiscard]] const TevRegisters& tev_konst() const { return tev_konst_; }

    // Whether `reg` is a BP register (else load_bp throws), and whether it has a side effect
    // the FIFO hands to its BP sink: Dolphin's BPWritten runs these even when the value does
    // not change (draw done, PE tokens, EFB copy, bounding box clears, pixel perf clear,
    // TLUT loads, texture invalidate, preload).
    [[nodiscard]] static bool is_bp_register(std::uint8_t reg);
    [[nodiscard]] static bool bp_has_side_effect(std::uint8_t reg);
    // Whether `addr` is XF memory or an XF register (else load_xf throws).
    [[nodiscard]] static bool is_xf_address(std::uint32_t addr);

private:
    // For every stored register.
    void set(std::uint32_t& to, std::uint32_t value) {
        version_ += to != value;
        to = value;
    }

    std::uint64_t version_ = 1;
    std::span<const std::uint8_t> mem1_;
    std::vector<std::uint16_t> tmem_;
    VertexFormat vertex_;
    std::array<std::uint32_t, 2> cp_matrix_index_{};
    std::array<std::uint32_t, array::kCount> array_base_{}, array_stride_{};
    std::array<float, 3> last_normal_{};
    std::array<std::uint32_t, kXfSize> xf_{};
    std::array<std::uint32_t, 256> bp_{};
    TevRegisters tev_colors_{}, tev_konst_{};
};

}  // namespace ezy::gc::gx
