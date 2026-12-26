#pragma once

#include "gc/mem1_writes.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace ezy::gc::wii {

// AX as Wii games have it (see AxMicrocode; Dolphin's AXWii.cpp and AXStructs.h, read on 2026-12-26).
// Lists come every 3 ms (96 samples at 32 kHz), there is a third auxiliary bus, C, and the voices'
// samples are in the main memory. The remotes' speakers get silence.
class AxWiiMicrocode {
public:
    static constexpr std::size_t kSamples = 96, kPerMs = 32, kRemoteSamples = 18;
    static constexpr std::uint64_t kListCycles = 2500;
    using Send = std::function<void(std::uint32_t mail, std::uint64_t cycles)>;
    using Reset = std::function<void()>;

    [[nodiscard]] static bool known(std::uint32_t crc);

    AxWiiMicrocode(std::span<std::uint8_t> memory, Send send, Reset reset)
        : memory_(memory), send_(std::move(send)), reset_(std::move(reset)) {}
    void set_mem1_writes(Mem1Writes writes) { writes_ = writes; }
    void start(std::uint32_t crc);
    void receive(std::uint32_t mail);

private:
    using Bus = std::array<std::int32_t, kSamples>;
    using Buses = std::array<Bus, 3>;  // left, right, surround
    static constexpr std::size_t kMostWords = 150;
    using Voice = std::array<std::uint16_t, kMostWords>;

    void run_list(std::uint32_t address, std::uint32_t words);
    void set_up(std::uint32_t address);
    void mix_voices(std::uint32_t address);
    void mix_voice(Voice& voice, std::size_t first, std::size_t count);
    void compress(std::uint16_t threshold, std::uint16_t release, std::uint32_t table);
    void output(std::uint32_t address, std::uint16_t volume);
    // How far the way from the last volume to this one is at each sample.
    [[nodiscard]] static std::array<std::uint16_t, kSamples> ramp(std::uint16_t& last, std::uint16_t volume);

    [[nodiscard]] std::uint16_t read16(std::uint32_t address) const;
    [[nodiscard]] std::uint32_t read32(std::uint32_t address) const;
    void write(std::uint32_t address, std::span<const std::uint8_t> bytes);
    void upload(std::uint32_t address, const Bus& bus);
    [[nodiscard]] Bus download(std::uint32_t address) const;

    enum class State : std::uint8_t { ListSize, ListAddress, NextTask };

    std::span<std::uint8_t> memory_;
    Mem1Writes writes_;
    Send send_;
    Reset reset_;
    std::uint32_t crc_ = 0;
    bool old_ = false;      // other numbers of commands, and voices updated each millisecond
    bool filters_ = false;  // voices with a biquad filter
    State state_ = State::ListSize;
    std::uint32_t list_words_ = 0;
    std::array<Buses, 4> buses_{};  // main, aux A, B and C
    std::array<std::uint16_t, 3> aux_volume_{};
    std::uint16_t main_volume_ = 0;
    std::uint32_t compressor_ = 0;
};

}  // namespace ezy::gc::wii
