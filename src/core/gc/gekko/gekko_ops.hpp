#pragma once

// Internal to the Gekko interpreter: the decode tables, instruction field extraction and the
// CPU services only instruction handlers may use, shared by gekko.cpp and the files that
// implement instructions.
//
// Invalid instruction forms (the PEM's "invalid form": update loads with rA = 0 or rA = rD,
// lmw/lswi loading rA, stwcx. with Rc = 0, bcctr that decrements CTR...): where the result
// is well known (documented by the 750 manual or matched by Dolphin against hardware), the
// instruction runs that way, with a comment at the handler; where the result is undefined
// and nothing observed relies on it, it stops emulation with GekkoError (Gekko::
// unimplemented), like an unknown opcode. Today the only stopping case is bcctr with
// BO[2] = 0.

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <cstddef>
#include <cstdint>

#include "gc/gekko/gekko.hpp"
#include "jit/context.hpp"

namespace ezy::gc {

// The IPL and the SDK both map at least the first 16 MiB read/write for both
// privilege levels. Check the live pair, since the guest can replace it at any time.
inline constexpr std::uint32_t kFastRamSize = 0x01000000u;
inline bool maps_fast_ram(const std::array<std::uint32_t, 8>& bats) {
    return (bats[0] == 0x800001FFu || bats[0] == 0x80001FFFu) && bats[1] == 2;
}
// The SDK splits cached MEM1 across DBAT0 (16 MiB) and DBAT2 (8 MiB).
// DBAT1 must not shadow the second range. The IPL uses one large DBAT0.
inline constexpr std::uint32_t kFullRamSize = 0x01800000u;
// The Wii's MEM2, in physical addresses. A span of its whole memory starts at physical 0 and goes
// through the hole between both, where nothing but devices is.
inline constexpr std::uint32_t kMem2Base = 0x10000000u, kMem2Size = 0x04000000u;
inline constexpr std::uint32_t kWiiRamEnd = kMem2Base + kMem2Size;
// Whether `bytes` at `physical` are RAM, in a memory of `size`.
inline constexpr bool is_ram(std::uint32_t physical, std::uint32_t bytes, std::size_t size) {
    return std::uint64_t{physical} + bytes <= size && (physical >= kMem2Base || std::uint64_t{physical} + bytes <= kFullRamSize);
}
inline bool maps_upper_ram(const std::array<std::uint32_t, 8>& bats) {
    return bats[0] == 0x80001FFFu ||
           (bats[2] == 0xC0001FFFu && bats[4] == 0x810000FFu && bats[5] == 0x01000002u);
}
// The SDK's mapping of the locked cache, DBAT3, given maps_fast_ram(). DBAT1 and DBAT2 must be
// the SDK's too, or off, not to shadow it.
inline bool maps_locked_cache(const std::array<std::uint32_t, 8>& bats) {
    const auto elsewhere = [&](std::size_t i, std::uint32_t base) { return (bats[i] & 3u) == 0 || bats[i] == base; };
    return (bats[6] & 0xFFFE0002u) == 0xE0000002u && (bats[7] & 0xFFFE0003u) == 0xE0000002u && maps_fast_ram(bats) &&
           elsewhere(2, 0xC0001FFFu) && elsewhere(4, 0x810000FFu);
}
inline bool fast_ram_address(const std::array<std::uint32_t, 8>& bats, std::uint32_t ea) {
    return ea - 0x80000000u < kFastRamSize && maps_fast_ram(bats);
}

// Handlers by primary opcode (instruction bits 0-5), and by extended opcode (bits 21-30) for
// the primary opcodes that have one. Forms with a shorter extended opcode fill every slot
// it matches: XO-form arithmetic (9 bits + OE) both OE values; A-form (5 bits in 26-30) all
// 32 values of bits 21-25; the indexed quantized loads/stores (6 bits in 25-30) all 16
// values of W and I. Every unfilled slot stops emulation (Gekko::unimplemented).
struct GekkoDecodeTables {
    std::array<GekkoOp, 64> primary{};
    std::array<GekkoOp, 1024> op4{}, op19{}, op31{}, op59{}, op63{};
};

// An A-form instruction (5-bit extended opcode in bits 26-30) in a 1024-entry table: every
// value of bits 21-25 (frC, or frB for the ones without frC) decodes to it.
inline void fill_a_form(std::array<GekkoOp, 1024>& table, int xo, GekkoOp op) {
    for (int high = 0; high < 32; ++high) table[static_cast<std::size_t>((high << 5) | xo)] = op;
}

// Built once: the dispatchers, then each instruction file's install function.
const GekkoDecodeTables& gekko_decode_tables();
// gekko_integer.cpp: integer, branch, load/store, CR, SPR, system and cache instructions.
void install_integer_ops(GekkoDecodeTables& tables);
// gekko_fpu.cpp: floating-point loads/stores, arithmetic, conversions, compares and FPSCR.
void install_fpu_ops(GekkoDecodeTables& tables);
// gekko_paired.cpp: paired singles and the quantized loads/stores.
void install_paired_ops(GekkoDecodeTables& tables);

// The Gekko services that only make sense while step() executes an instruction (they can
// fault, and a fault ends the instruction with an exception only step() catches). Private
// in Gekko; instruction handlers reach them here.
struct GekkoOps {
    static const GekkoDecodeTables& tables(const Gekko& cpu) { return *cpu.tables_; }
private:
    // A live DBAT0 match guarantees a contiguous, writable mapping throughout
    // data_ram_. An unaligned transfer is safe only if the whole value fits.
    template<typename T>
    static std::uint8_t* direct(Gekko& cpu, std::uint32_t ea) {
        const auto offset = ea - 0x80000000u;
        if (cpu.s_.data_ram) {
            const bool inside = (cpu.s_.msr & Gekko::kMsrDr) && std::uint64_t{offset} + sizeof(T) <= cpu.s_.data_ram &&
                                !cpu.data_ram_.empty();
            return inside ? cpu.data_ram_.data() + offset : nullptr;
        }
        if (std::uint64_t{offset} + sizeof(T) > cpu.data_ram_.size() ||
            !(cpu.s_.msr & Gekko::kMsrDr) || !maps_fast_ram(cpu.s_.dbat)) return nullptr;
        if (offset > kFastRamSize - sizeof(T) && !maps_upper_ram(cpu.s_.dbat)) return nullptr;
        return cpu.data_ram_.data() + offset;
    }

    template<typename T>
    static T big_endian(T value) {
        if constexpr (std::endian::native == std::endian::big || sizeof(T) == 1) return value;
        if constexpr (sizeof(T) == 2) return static_cast<T>((value << 8) | (value >> 8));
        if constexpr (sizeof(T) == 4)
            return (value >> 24) | ((value >> 8) & 0xFF00u) | ((value << 8) & 0xFF0000u) | (value << 24);
        if constexpr (sizeof(T) == 8)
            return (std::uint64_t{big_endian(static_cast<std::uint32_t>(value))} << 32) |
                   big_endian(static_cast<std::uint32_t>(value >> 32));
    }

    template<typename T, T (Gekko::*Slow)(std::uint32_t)>
    static T read(Gekko& cpu, std::uint32_t ea) {
        const auto* p = direct<T>(cpu, ea);
        if (!p) return (cpu.*Slow)(ea);
        T value;
        std::memcpy(&value, p, sizeof(T));
        return big_endian(value);
    }

    template<typename T, void (Gekko::*Slow)(std::uint32_t, T)>
    static void write(Gekko& cpu, std::uint32_t ea, T value) {
        auto* p = direct<T>(cpu, ea);
        if (!p) return (cpu.*Slow)(ea, value);
        value = big_endian(value);
        cpu.bus_.mem1_writes().note(ea - 0x80000000u, sizeof(T));
        std::memcpy(p, &value, sizeof(T));
    }

public:
    // Where `bytes` at `ea` are in `ram` if something else than the usual BATs maps them there,
    // else nullptr, as for an address that is not a multiple of the size or of 4: some of those
    // raise an exception. For a store, also if there is compiled code; it notes the write.
    static std::uint8_t* far_ram(Gekko& cpu, std::uint32_t ea, std::uint32_t bytes, bool store, std::uint8_t* ram,
                                 std::size_t size) noexcept {
        if ((ea & (std::min(bytes, 4u) - 1)) != 0 || (ea & 4095) + bytes > 4096) return nullptr;
        const auto at = cpu.try_data_address(ea, store);
        if (!at || !is_ram(*at, bytes, size)) return nullptr;
        if (store) {
            const auto& writes = cpu.bus_.mem1_writes();
            if (writes.code_lines && (writes.code_lines[*at >> Mem1Writes::line_shift] ||
                                      writes.code_lines[(*at + bytes - 1) >> Mem1Writes::line_shift]))
                return nullptr;
            writes.note(*at, bytes);
        }
        return ram + *at;
    }
    // Execute a paired transfer, D-form or indexed, only when it cannot reach a device,
    // raise an exception or modify the native block's source instructions. The host has to
    // round as the guest does, as in native code.
    // `ram` is what the usual BATs map from 0x80000000 on, checked at the block's entry. The
    // caller has the address and, after an update form, stores it.
    template <bool Store, bool One>
    static bool try_psq(Gekko& cpu, std::uint32_t word, std::uint32_t ea, std::span<std::uint8_t> ram,
                        std::uint32_t code_page, std::uint8_t* locked_cache) noexcept;
    // The same for native code (a jit::Helper): 0 if it was done. `what` has the instruction in its
    // low half and the size of `ram` in the high one, `page` the code page.
    template <bool Store, bool One>
    static std::uint64_t transfer_pair(jit::Context* ctx, std::uint64_t what, std::uint64_t page, std::uint64_t ea) noexcept;
    static std::uint8_t read8(Gekko& cpu, std::uint32_t ea) { return read<std::uint8_t, &Gekko::read8>(cpu, ea); }
    static std::uint16_t read16(Gekko& cpu, std::uint32_t ea) { return read<std::uint16_t, &Gekko::read16>(cpu, ea); }
    static std::uint32_t read32(Gekko& cpu, std::uint32_t ea) { return read<std::uint32_t, &Gekko::read32>(cpu, ea); }
    static std::uint64_t read64(Gekko& cpu, std::uint32_t ea) { return read<std::uint64_t, &Gekko::read64>(cpu, ea); }
    static void write8(Gekko& cpu, std::uint32_t ea, std::uint8_t value) { write<std::uint8_t, &Gekko::write8>(cpu, ea, value); }
    static void write16(Gekko& cpu, std::uint32_t ea, std::uint16_t value) { write<std::uint16_t, &Gekko::write16>(cpu, ea, value); }
    static void write32(Gekko& cpu, std::uint32_t ea, std::uint32_t value) { write<std::uint32_t, &Gekko::write32>(cpu, ea, value); }
    static void write64(Gekko& cpu, std::uint32_t ea, std::uint64_t value) { write<std::uint64_t, &Gekko::write64>(cpu, ea, value); }
    [[noreturn]] static void raise(Gekko& cpu, Gekko::Exception kind, std::uint32_t srr1_cause = 0) {
        cpu.raise(kind, srr1_cause);
    }
    [[noreturn]] static void raise_alignment(Gekko& cpu, std::uint32_t ea, std::uint32_t word) {
        cpu.raise_alignment(ea, word);
    }
    static void require_supervisor(Gekko& cpu) { cpu.require_supervisor(); }
};

// Instruction fields (PEM numbering: bit 0 is the MSB).
namespace ppc_fields {
constexpr int rd(std::uint32_t w) { return static_cast<int>((w >> 21) & 31); }  // also rS, frD, frS, BO, TO, crbD
constexpr int ra(std::uint32_t w) { return static_cast<int>((w >> 16) & 31); }  // also frA, BI, crbA
constexpr int rb(std::uint32_t w) { return static_cast<int>((w >> 11) & 31); }  // also frB, SH, NB, crbB
constexpr int rc_field(std::uint32_t w) { return static_cast<int>((w >> 6) & 31); }  // frC (A-form)
constexpr int crfd(std::uint32_t w) { return static_cast<int>((w >> 23) & 7); }
constexpr int crfs(std::uint32_t w) { return static_cast<int>((w >> 18) & 7); }
constexpr int mb(std::uint32_t w) { return static_cast<int>((w >> 6) & 31); }
constexpr int me(std::uint32_t w) { return static_cast<int>((w >> 1) & 31); }
// The rotate mask from MB to ME (bit 0 = MSB), wrapping around when MB > ME.
constexpr std::uint32_t rotate_mask(int first, int last) {
    const auto high = 0xFFFFFFFFu >> first;
    const auto low = 0xFFFFFFFFu << (31 - last);
    return first <= last ? high & low : high | low;
}
constexpr std::uint32_t uimm(std::uint32_t w) { return w & 0xFFFF; }
constexpr std::uint32_t simm(std::uint32_t w) {
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(w & 0xFFFF)));
}
constexpr bool rc(std::uint32_t w) { return (w & 1) != 0; }  // also LK
constexpr bool oe(std::uint32_t w) { return (w & 0x400) != 0; }
constexpr bool aa(std::uint32_t w) { return (w & 2) != 0; }
constexpr int xo10(std::uint32_t w) { return static_cast<int>((w >> 1) & 0x3FF); }
// mfspr/mtspr/mftb: the SPR number, its two 5-bit halves swapped back.
constexpr int spr_number(std::uint32_t w) { return static_cast<int>(((w >> 16) & 31) | (((w >> 11) & 31) << 5)); }
}  // namespace ppc_fields

// Effective addresses of loads and stores: (rA|0) + d and (rA|0) + rB, where rA = 0 reads as
// zero; the update forms use rA itself. rA = 0 and (for loads) rA = rD are invalid update
// forms that run as Dolphin's interpreter runs them: r0 is used as a register, and rA
// (written last) ends with the EA.
inline std::uint32_t gpr_or_zero(const Gekko& cpu, int index) {
    return index == 0 ? 0 : cpu.state().gpr[static_cast<std::size_t>(index)];
}
inline std::uint32_t ea_d(Gekko& cpu, std::uint32_t w) { return gpr_or_zero(cpu, ppc_fields::ra(w)) + ppc_fields::simm(w); }
inline std::uint32_t ea_x(Gekko& cpu, std::uint32_t w) {
    return gpr_or_zero(cpu, ppc_fields::ra(w)) + cpu.state().gpr[static_cast<std::size_t>(ppc_fields::rb(w))];
}
inline std::uint32_t ea_du(Gekko& cpu, std::uint32_t w) {
    return cpu.state().gpr[static_cast<std::size_t>(ppc_fields::ra(w))] + ppc_fields::simm(w);
}
inline std::uint32_t ea_xu(Gekko& cpu, std::uint32_t w) {
    return cpu.state().gpr[static_cast<std::size_t>(ppc_fields::ra(w))] +
           cpu.state().gpr[static_cast<std::size_t>(ppc_fields::rb(w))];
}

}  // namespace ezy::gc
