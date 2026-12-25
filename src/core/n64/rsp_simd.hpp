#pragma once

#include <array>
#include <cstdint>
#include <span>

#if defined(_M_X64) || defined(__x86_64__)
#define EZY_N64_RSP_SIMD 1
#else
#define EZY_N64_RSP_SIMD 0
#endif

#if EZY_N64_RSP_SIMD
namespace ezy::n64 {

// The RSP's vector unit on x86-64 (SSE4.1, which every CPU has had since 2008): the results and the
// saved state of RspVector, lane for lane, which is the reference it is tested against and the
// one other hosts use. The 48-bit accumulators are kept as three vectors of 16 bits, and each flag
// as a mask per lane.
class RspSimd {
public:
    using Vector = std::array<std::uint16_t, 8>;
    // One ALU instruction or one LWC2/SWC2, for native code: no exception, no other state.
    using AluOp = void (*)(RspSimd& self, std::uint32_t word) noexcept;
    using MemoryOp = void (*)(RspSimd& self, std::uint32_t word, std::uint32_t base, std::uint8_t* dmem) noexcept;

    void execute(std::uint32_t word, std::uint32_t& scalar);
    void access_memory(std::uint32_t word, std::uint32_t base, std::span<std::uint8_t, 0x1000> dmem) {
        memory_op(word)(*this, word, base, dmem.data());
    }
    [[nodiscard]] static AluOp alu_op(std::uint32_t word) { return kAlu[word & 63]; }
    [[nodiscard]] static MemoryOp memory_op(std::uint32_t word);

    template <class Ar>
    void serialize(Ar& ar) {
        Saved saved = save();
        ar(saved.registers), ar(saved.accumulator), ar(saved.vco), ar(saved.vcc), ar(saved.vce);
        ar(div_input_), ar(div_output_), ar(div_high_pending_);
        if constexpr (Ar::kLoading) {
            for (const auto lane : saved.accumulator) {
                if (lane < -(1LL << 47) || lane >= (1LL << 47)) ar.fail();
            }
            load(saved);
        }
    }

private:
    struct Ops;
    struct Saved {
        std::array<Vector, 32> registers{};
        std::array<std::int64_t, 8> accumulator{};
        std::uint16_t vco = 0, vcc = 0;
        std::uint8_t vce = 0;
    };
    [[nodiscard]] std::int64_t accumulator(unsigned lane) const;
    void set_accumulator(unsigned lane, std::int64_t value);
    [[nodiscard]] Saved save() const;
    void load(const Saved& saved);
    [[nodiscard]] std::uint32_t read_control(unsigned reg) const;
    void write_control(unsigned reg, std::uint32_t value);
    void divide(unsigned op, Vector& dest, unsigned lane, std::uint16_t input);
    static const std::array<AluOp, 64> kAlu;

    alignas(16) std::array<Vector, 32> registers_{};
    alignas(16) Vector low_{}, middle_{}, high_{};  // of the accumulators
    // VCO: carry and not equal. VCC: compare and clip. VCE. All ones where set.
    alignas(16) Vector carry_{}, unequal_{}, compare_{}, clip_{}, extension_{};
    std::uint16_t div_input_ = 0, div_output_ = 0;
    bool div_high_pending_ = false;
};

}  // namespace ezy::n64
#endif
