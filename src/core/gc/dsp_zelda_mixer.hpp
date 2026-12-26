#pragma once

#include "gc/mem1_writes.hpp"

#include <array>
#include <cstdint>
#include <span>

namespace ezy::gc {

// The mixing of Nintendo EAD's microcode (ZeldaMicrocode has its mails), in C++ instead of
// running the DSP. The formats are those Dolphin documents (ZeldaAudioRenderer in
// Core/HW/DSPHLE/UCodes/Zelda.cpp, master, read on 2026-12-23).
//
// A frame is 80 samples (2.5 ms at 32 kHz). Each voice has a block of 192 words in MEM1, whose
// first 128 are written back. Its samples come from a waveform generator, from ARAM (AFC, an
// ADPCM of 16 samples in 5 or 9 bytes; 8 or 16-bit PCM) or from MEM1; they are resampled,
// filtered, and mixed with volume ramps into buses, either up to six chosen by the game or
// those of a position around the listener. Four reverbs read and write rings of frames in MEM1.
//
// Differences from the hardware:
//   - The front and back halves of a position would be encoded for a Dolby Pro Logic II decoder
//     (Dolphin drops the back). Here a voice is as loud wherever it is between them.
//   - A volume ramp has 80 steps, not 32, and buses saturate.
//   - The variable FIR filter, and the filters Twilight Princess adds to a frame, are left out.
// Addresses outside the memory read as zeros and drop what is written.
class ZeldaMixer {
public:
    static constexpr std::size_t kSamples = 80;
    static constexpr std::size_t kVoiceWords = 0xC0, kStoredWords = 0x80;

    ZeldaMixer(std::span<std::uint8_t> mem1, std::span<const std::uint8_t> aram) : mem1_(mem1), aram_(aram) {}
    void set_mem1_writes(Mem1Writes writes) { writes_ = writes; }

    // The microcode starts. `loud`: this version doubles the volumes of positions.
    void start(bool loud);
    // The setup command's addresses: the voices, the tables (resampling, patterns, sines), the
    // AFC coefficients and the reverbs.
    void set_up(std::uint32_t voices, std::uint32_t tables, std::uint32_t afc, std::uint32_t reverbs);
    void set_sample_base(std::uint32_t base) { sample_base_ = base; }
    // The render command's volume (4.12) and buffers, which each frame advances.
    void set_output(std::uint16_t volume, std::uint32_t left, std::uint32_t right);

    void begin_frame();
    void add_voice(std::uint32_t index);
    void end_frame();

private:
    using Bus = std::array<std::int16_t, kSamples>;
    using Voice = std::array<std::uint16_t, kVoiceWords>;
    enum BusName : std::size_t {
        FrontLeft, FrontRight, BackLeft, BackRight,
        FrontLeftReverb, FrontRightReverb, BackLeftReverb, BackRightReverb,
        Reverb0, Reverb1, Extra0, Extra1, Extra2, kBuses
    };
    // The samples of a voice before resampling: the last 4 of the previous frame, then up to
    // 0x50E (the ratio and position at their largest), whose last AFC block may be cut short.
    static constexpr std::size_t kKept = 4;
    using Raw = std::array<std::int16_t, kKept + 0x520>;

    [[nodiscard]] Bus* bus_at(std::uint16_t dsp_address);
    void load_samples(Voice& voice, Bus& samples);
    void read_pattern(Voice& voice, Bus& samples, std::size_t pattern, bool modulated);
    template <class Sample>
    void read_pcm(Voice& voice, std::span<std::int16_t> out) const;
    void read_afc(Voice& voice, std::span<std::int16_t> room, std::size_t count) const;
    void decode_afc(Voice& voice, std::int16_t* out, std::size_t blocks) const;
    void read_main_memory(Voice& voice, std::span<std::int16_t> out) const;
    void resample(Voice& voice, const Raw& raw, Bus& samples) const;
    void mix_position(Voice& voice, const Bus& samples);
    void mix_channels(Voice& voice, const Bus& samples);
    void read_reverbs();
    void write_reverbs();

    [[nodiscard]] std::uint8_t aram8(std::uint32_t at) const {
        at = (at + sample_base_) & 0x3FFFFFFF;
        return at < aram_.size() ? aram_[at] : std::uint8_t{0};
    }
    [[nodiscard]] std::uint16_t read16(std::uint32_t address) const;
    template <std::size_t N, class T>
    void read(std::uint32_t address, std::array<T, N>& words) const;
    void write(std::uint32_t address, const std::uint16_t* words, std::size_t count);
    void write(std::uint32_t address, const Bus& bus);

    std::span<std::uint8_t> mem1_;
    std::span<const std::uint8_t> aram_;
    Mem1Writes writes_;
    bool loud_ = false;
    std::uint32_t sample_base_ = 0;

    std::uint32_t voices_ = 0, reverbs_ = 0;
    std::array<std::int16_t, 0x100> resampling_{};  // 64 positions of 4 coefficients
    std::array<std::int16_t, 0x100> patterns_{};    // 4 of 64 samples; the last two change
    std::array<std::int16_t, 0x80> sines_{};
    std::array<std::int16_t, 0x20> afc_{};          // 16 pairs

    std::uint16_t volume_ = 0;
    std::uint32_t left_ = 0, right_ = 0;

    std::array<Bus, kBuses> buses_{};
    std::array<std::uint16_t, 4> reverb_frames_{};               // where each is in its ring
    std::array<std::array<std::int16_t, 8>, 4> reverb_last_{};  // the end of its last frame
};

}  // namespace ezy::gc
