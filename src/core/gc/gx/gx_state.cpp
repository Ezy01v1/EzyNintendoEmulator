#include "gc/gx/gx_state.hpp"

#include <bit>
#include <cstdio>

namespace ezy::gc::gx {

namespace {
// GetPhysicalAddressMask(false) (CommandProcessor.h): CP addresses on the GameCube.
constexpr std::uint32_t kPhysicalMask = 0x03FFFFFF;
constexpr std::uint8_t kBpMask = 0xFE;
constexpr std::uint32_t kBpValueMask = 0xFFFFFF;

std::string hex(std::uint32_t value, int digits) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%0*X", digits, value);
    return b;
}
}  // namespace

State::State(std::span<const std::uint8_t> mem1) : mem1_(mem1) {
    bp_[kBpMask] = kBpValueMask;  // Dolphin's BPInit
}

// --- CP ---

void State::load_cp(std::uint8_t reg, std::uint32_t value) {
    switch (reg & 0xF0) {
        case 0x00:
        case 0x10:
        case 0x20: return;  // performance-metric commands (UNKNOWN_00/10/20): accepted, no effect
        case 0x30: set(cp_matrix_index_[0], value); return;  // MATINDEX_A: accepted, stored
        case 0x40: set(cp_matrix_index_[1], value); return;  // MATINDEX_B: accepted, stored
        case 0x50: set(vertex_.vcd_lo, value); return;
        case 0x60: set(vertex_.vcd_hi, value); return;
        case 0x70: set(vertex_.vat_a[reg & 7u], value); return;
        case 0x80: set(vertex_.vat_b[reg & 7u], value); return;
        case 0x90: set(vertex_.vat_c[reg & 7u], value); return;
        case 0xA0: set(array_base_[reg & 15u], value & kPhysicalMask); return;
        case 0xB0: set(array_stride_[reg & 15u], value & 0xFF); return;
        default: throw GxError("LOAD_CP_REG of the unknown CP register " + hex(reg, 2), reg);
    }
}

// --- XF ---

bool State::is_xf_address(std::uint32_t a) {
    if (a < 0x1000) {
        return a < 0x100 || (a >= 0x400 && a < 0x460) || (a >= 0x500 && a < 0x680);
    }
    if (a >= kXfSize) return false;
    // XFRegWritten's "Unknown XF Reg" cases, and 0x1048-0x104F (its "Possible Normal Mtx XF reg?" case).
    return !(a == 0x1007 || (a >= 0x1013 && a <= 0x1017) || (a >= 0x1027 && a <= 0x103E) || (a >= 0x1048 && a <= 0x104F));
}

void State::load_xf(std::uint16_t addr, std::span<const std::uint32_t> values) {
    for (std::size_t i = 0; i < values.size(); ++i) {
        const std::uint32_t a = std::uint32_t{addr} + static_cast<std::uint32_t>(i);
        if (!is_xf_address(a)) {
            throw GxError("LOAD_XF_REG of " + std::to_string(values.size()) + " words from " + hex(addr, 4) +
                              " reaches " + hex(a, 4) + ", which is not XF memory or an XF register",
                          a);
        }
    }
    for (std::size_t i = 0; i < values.size(); ++i) set(xf_[addr + i], values[i]);
}

void State::load_indexed(int which, std::uint32_t word) {
    const unsigned arr = array::kXfA + (static_cast<unsigned>(which) & 3);
    const std::uint32_t index = word >> 16, count = ((word >> 12) & 0xF) + 1, addr = word & 0xFFF;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!is_xf_address(addr + i)) {
            throw GxError("LOAD_INDX_" + std::string(1, static_cast<char>('A' + (which & 3))) + " of " +
                              std::to_string(count) + " words to " + hex(addr, 4) + " reaches " + hex(addr + i, 4) +
                              ", which is not XF memory",
                          addr + i);
        }
    }
    const std::uint64_t from = std::uint64_t{array_base_[arr]} + std::uint64_t{index} * array_stride_[arr];
    if (from + 4ull * count > mem1_.size()) {
        throw GxError("LOAD_INDX_" + std::string(1, static_cast<char>('A' + (which & 3))) + " index " +
                          std::to_string(index) + " reads " + std::to_string(4 * count) + " bytes at " +
                          hex(static_cast<std::uint32_t>(from), 8) + ", outside MEM1",
                      static_cast<std::uint32_t>(from));
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* p = mem1_.data() + from + 4 * i;
        set(xf_[addr + i], std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3]);
    }
}

float State::xf_float(std::uint16_t addr) const { return std::bit_cast<float>(xf(addr)); }

std::array<float, 12> State::position_matrix(unsigned index) const {
    std::array<float, 12> m{};
    for (unsigned i = 0; i < 12; ++i) m[i] = xf_float(static_cast<std::uint16_t>((index & 63) * 4 + i));
    return m;
}

std::array<float, 9> State::normal_matrix(unsigned index) const {
    std::array<float, 9> m{};
    for (unsigned i = 0; i < 9; ++i) m[i] = xf_float(static_cast<std::uint16_t>(0x400 + (index & 31) * 3 + i));
    return m;
}

std::array<float, 12> State::post_matrix(unsigned index) const {
    std::array<float, 12> m{};
    for (unsigned i = 0; i < 12; ++i) m[i] = xf_float(static_cast<std::uint16_t>(0x500 + (index & 63) * 4 + i));
    return m;
}

Viewport State::viewport() const {
    return {xf_float(0x101A), xf_float(0x101B), xf_float(0x101C), xf_float(0x101D), xf_float(0x101E), xf_float(0x101F)};
}

Projection State::projection() const {
    Projection p{};
    for (unsigned i = 0; i < 6; ++i) p.raw[i] = xf_float(static_cast<std::uint16_t>(0x1020 + i));
    p.orthographic = (xf_[0x1026] & 1) != 0;
    return p;
}

namespace {
LitChannel decode_lit(std::uint32_t v) {
    return {(v & 1) != 0,
            (v >> 1 & 1) != 0,
            static_cast<std::uint8_t>((v >> 2 & 0xF) | (v >> 11 & 0xF) << 4),
            (v >> 6 & 1) != 0,
            static_cast<std::uint8_t>(v >> 7 & 3),
            static_cast<std::uint8_t>(v >> 9 & 3)};
}
}  // namespace

LitChannel State::color_channel(unsigned channel) const { return decode_lit(xf_[0x100E + (channel & 1)]); }
LitChannel State::alpha_channel(unsigned channel) const { return decode_lit(xf_[0x1010 + (channel & 1)]); }

TexGen State::tex_gen(unsigned i) const {
    const std::uint32_t v = xf_[0x1040 + (i & 7)];
    return {(v >> 1 & 1) != 0,
            (v >> 2 & 1) != 0,
            static_cast<std::uint8_t>(v >> 4 & 7),
            static_cast<std::uint8_t>(v >> 7 & 0x1F),
            static_cast<std::uint8_t>(v >> 12 & 7),
            static_cast<std::uint8_t>(v >> 15 & 7)};
}

PostTexGen State::post_tex_gen(unsigned i) const {
    const std::uint32_t v = xf_[0x1050 + (i & 7)];
    return {static_cast<std::uint8_t>(v & 0x3F), (v >> 8 & 1) != 0};
}

// --- BP ---

bool State::is_bp_register(std::uint8_t reg) {
    if (reg == 0x05 || reg == 0x4C || reg == 0xFF) return false;
    if (reg >= 0x5A && reg <= 0x5F) return false;
    if (reg >= 0x6A && reg <= 0x7F) return false;
    // Texture units (0x80-0xBF): TexUnitAddress register 7 (bits 2-4) is UNKNOWN.
    if ((reg & 0xC0) == 0x80 && ((reg >> 2) & 7) == 7) return false;
    return true;
}

bool State::bp_has_side_effect(std::uint8_t reg) {
    switch (reg) {
        case 0x45:  // SETDRAWDONE
        case 0x47:  // PE_TOKEN_ID
        case 0x48:  // PE_TOKEN_INT_ID
        case 0x52:  // TRIGGER_EFB_COPY (copies and clears)
        case 0x55:  // CLEARBBOX1
        case 0x56:  // CLEARBBOX2
        case 0x57:  // CLEAR_PIXEL_PERF
        case 0x63:  // PRELOAD_MODE
        case 0x64:  // LOADTLUT0
        case 0x65:  // LOADTLUT1
        case 0x66:  // TEXINVALIDATE
            return true;
        default: return false;
    }
}

void State::load_bp(std::uint32_t word) {
    const auto reg = static_cast<std::uint8_t>(word >> 24);
    if (!is_bp_register(reg)) {
        throw GxError("LOAD_BP_REG of the unknown BP register " + hex(reg, 2) + " (value " +
                          hex(word & kBpValueMask, 6) + ")",
                      reg);
    }
    const std::uint32_t mask = bp_[kBpMask];
    const std::uint32_t stored = (bp_[reg] & ~mask) | (word & mask & kBpValueMask);
    if (reg == 0x65) {
        // BPStructs' LOADTLUT1 latches the palette now, including repeated writes.
        const std::size_t address = (bp_[0x64] << 5) & 0x01FFFFFF;
        const std::size_t offset = (stored & 0x3FF) * 256;
        const std::size_t count = (stored >> 10 & 0x7FF) * 16;
        if (count != 0) {
            if (address + count * 2 > mem1_.size()) throw GxError("BP 0x65: TLUT source outside MEM1", reg);
            if (tmem_.empty()) tmem_.resize(512 * 1024);  // 1 MiB of TMEM
            for (std::size_t i = 0; i < count; ++i) {
                const auto* pair = mem1_.data() + address + i * 2;
                tmem_[offset + i] = static_cast<std::uint16_t>(unsigned{pair[0]} << 8 | pair[1]);
            }
        }
    }
    if (reg == 0x63 && (stored & 0x1FFFF) != 0) {
        throw GxError("BP 0x63: manually preloaded GX textures are not implemented", reg);
    }
    if (reg >= 0xE0 && reg <= 0xE7) {
        // BPStructs.cpp BPMEM_TEV_COLOR_RA/BG: two signed 11-bit channels into the colour or
        // the konst register that bit 23 names.
        const auto s11 = [](std::uint32_t v) { return static_cast<std::int32_t>(v << 21) >> 21; };
        auto& regs = (stored >> 23 & 1) != 0 ? tev_konst_ : tev_colors_;
        auto& c = regs[(reg - 0xE0u) >> 1];
        if ((reg & 1) == 0) {
            c[0] = s11(stored & 0x7FF), c[3] = s11(stored >> 12 & 0x7FF);
        } else {
            c[2] = s11(stored & 0x7FF), c[1] = s11(stored >> 12 & 0x7FF);
        }
    }
    // A palette can change without its registers; what only triggers something is no state.
    if (reg == 0x65 || (reg != kBpMask && bp_[reg] != stored && !bp_has_side_effect(reg))) ++version_;
    if (reg != kBpMask) bp_[kBpMask] = kBpValueMask;
    bp_[reg] = stored;
}

std::span<const std::uint16_t> State::palette(std::size_t offset, std::size_t entries) const {
    if (offset > tmem_.size() || entries > tmem_.size() - offset) {
        throw GxError("GX texture references a TLUT outside initialized TMEM", 0x98);
    }
    return std::span<const std::uint16_t>(tmem_).subspan(offset, entries);
}

}  // namespace ezy::gc::gx
