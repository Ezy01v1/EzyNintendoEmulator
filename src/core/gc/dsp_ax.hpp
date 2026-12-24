#pragma once

#include "gc/mem1_writes.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace ezy::gc {

// The SDK's audio microcode, AX, which most GameCube games use, mixed in C++ instead of running
// the DSP. The formats and the protocol are those Dolphin documents (Core/HW/DSPHLE/UCodes/AX.*,
// AXStructs.h, AXVoice.h, and Core/DSP/DSPAccelerator.cpp; master, read on 2026-12-23).
//
// Every 5 ms (160 samples at 32 kHz) the CPU sends 0xBABE0000 | words and then the address of a
// command list. The commands fill nine buses (main, aux A and aux B; each left, right and
// surround), mix the voices into them, exchange the aux buses with the CPU (which runs the
// effects) and write the result, 16-bit right and left, for the AI DMA. The answer is DSP_YIELD
// (0xDCD10002) with the DSP interrupt; the CPU then sends 0xCDD10003 to go on.
//
// Differences from the hardware: a list takes no time (its answer waits kListCycles), the 4-tap
// resampler interpolates with a cubic instead of the table in the DSP's data ROM, and the
// initial time delay (a phase shift between the ears) is ignored. Addresses outside the memory
// read as zeros and drop what is written, as do unknown commands with the rest of their list.
class AxMicrocode {
public:
    static constexpr std::uint64_t kListCycles = 2500;  // what an empty list takes on hardware
    static constexpr std::size_t kSamples = 160, kPerMs = 32;

    // Sends a mail to the CPU with the DSP interrupt, `cycles` from now.
    using Send = std::function<void(std::uint32_t mail, std::uint64_t cycles)>;
    // The CPU asked for the DSP ROM.
    using Reset = std::function<void()>;

    [[nodiscard]] static bool known(std::uint32_t crc);

    AxMicrocode(std::span<std::uint8_t> mem1, std::span<const std::uint8_t> aram, Send send, Reset reset)
        : mem1_(mem1), aram_(aram), send_(std::move(send)), reset_(std::move(reset)) {}

    void set_mem1_writes(Mem1Writes writes) { writes_ = writes; }
    void start(std::uint32_t crc);
    void receive(std::uint32_t mail);

private:
    using Bus = std::array<std::int32_t, kSamples>;
    using Buses = std::array<Bus, 3>;  // left, right, surround
    // A voice's parameter block, as the words in memory.
    static constexpr std::size_t kVoiceWords = 98;
    using Voice = std::array<std::uint16_t, kVoiceWords>;
    // One bus of a voice: mixed or not, and with its volume ramp or not.
    struct Into { bool on = false, ramp = false; };
    using Routing = std::array<Into, 9>;  // main, aux A, aux B; each left, right, surround

    void run_list(std::uint32_t address, std::uint32_t words);
    void load_list(std::uint32_t address, std::uint32_t words);
    void set_up(std::uint32_t address);
    void mix_voices(std::uint32_t address);
    void mix_voice(Voice& voice, std::size_t first);
    [[nodiscard]] Routing routing(std::uint16_t control) const;
    void compress(std::uint16_t threshold, std::uint16_t release, std::uint32_t table);
    void output(std::uint32_t address);

    [[nodiscard]] std::uint16_t read16(std::uint32_t address) const;
    [[nodiscard]] std::int32_t read32(std::uint32_t address) const;
    void write(std::uint32_t address, std::span<const std::uint8_t> bytes);
    void upload(std::uint32_t address, const Bus& bus);
    [[nodiscard]] Bus download(std::uint32_t address) const;

    enum class State : std::uint8_t { ListSize, ListAddress, NextTask };

    std::span<std::uint8_t> mem1_;
    std::span<const std::uint8_t> aram_;
    Mem1Writes writes_;
    Send send_;
    Reset reset_;
    // The first AX has no low-pass filter in its voices, and other mixer control bits.
    bool first_version_ = false;
    State state_ = State::ListSize;
    std::uint32_t list_words_ = 0;
    std::vector<std::uint16_t> list_;
    Buses main_{}, aux_a_{}, aux_b_{};
    std::uint32_t compressor_ = 0;  // release steps left
};

}  // namespace ezy::gc
