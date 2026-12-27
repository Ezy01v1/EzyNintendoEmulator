#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

// What the voices of the AX microcode are on both consoles: see AxMicrocode and AxWiiMicrocode.
namespace ezy::gc::ax {

inline std::int16_t clamp16(std::int64_t value) { return static_cast<std::int16_t>(std::clamp<std::int64_t>(value, -32768, 32767)); }
inline std::int16_t s16(std::uint16_t value) { return static_cast<std::int16_t>(value); }
inline std::uint16_t u16(int value) { return static_cast<std::uint16_t>(value); }
inline std::uint32_t pair(const std::uint16_t* words) { return std::uint32_t{words[0]} << 16 | words[1]; }

// The part of a voice's parameter block that says what it plays, by words from the first.
inline constexpr std::size_t kLooping = 0, kFormat = 1, kLoopAddress = 2, kEndAddress = 4, kAddress = 6, kCoefficients = 8,
                             kGain = 24, kPredictor = 25, kHistory = 26, kRatio = 28, kFraction = 30, kLastSamples = 31,
                             kLoopPredictor = 35, kLoopHistory = 36;

struct Source {
    std::span<const std::uint8_t> memory;  // where the samples are: ARAM, or all of the Wii's memory
    std::uint16_t* sound;                  // kLooping and on
    std::uint16_t& running;
    std::uint16_t stream;
    std::uint16_t* loops;                  // counts them for a stream, if the block has where
};

// The DSP's accelerator: reads a voice's samples from its memory and decodes them. Addresses count
// samples: nibbles for ADPCM (whose frames are 16 nibbles, the first two a header), bytes or
// 16-bit words for PCM.
class SampleReader {
public:
    explicit SampleReader(const Source& source)
        : aram_(source.memory),
          source_(source),
          voice_(source.sound),
          start_(pair(voice_ + kLoopAddress) & 0x3FFFFFFF),
          end_(pair(voice_ + kEndAddress) & 0x3FFFFFFF),
          at_(pair(voice_ + kAddress) & 0xBFFFFFFF),
          predictor_(voice_[kPredictor] & 0x7F),
          y1_(s16(voice_[kHistory])),
          y2_(s16(voice_[kHistory + 1])) {}

    void save() {
        voice_[kAddress] = static_cast<std::uint16_t>(at_ >> 16);
        voice_[kAddress + 1] = static_cast<std::uint16_t>(at_);
        voice_[kPredictor] = predictor_;
        voice_[kHistory] = u16(y1_);
        voice_[kHistory + 1] = u16(y2_);
    }

    std::int16_t next() {
        if (stopped_) return 0;
        const std::uint16_t format = voice_[kFormat];
        const int c1 = s16(voice_[kCoefficients + (predictor_ >> 4) * 2]);
        const int c2 = s16(voice_[kCoefficients + (predictor_ >> 4) * 2 + 1]);
        std::int16_t value = 0;
        std::uint32_t past_end = 1;
        if ((format >> 2 & 3) == 0) {
            const int nibble = (byte(at_ >> 1) >> ((at_ & 1) ? 0 : 4)) & 15;
            const int delta = (nibble >= 8 ? nibble - 16 : nibble) * (1 << (predictor_ & 15));
            value = clamp16(std::int64_t{delta} + ((0x400 + std::int64_t{c1} * y1_ + std::int64_t{c2} * y2_) >> 11));
            ++at_;
            // An end at the header of a frame: the hardware goes back without its exception.
            if ((end_ & 15) == 0 && at_ == end_) at_ = start_ + 1;
            else if ((end_ & 15) == 1 && at_ == end_ - 1) at_ = start_;
            else if ((at_ & 15) == 0) {
                predictor_ = byte(at_ >> 1) & 0x7F;
                at_ += 2;
                past_end = 3;
            }
        } else {
            static constexpr std::array<int, 4> kShift = {11, 0, 16, 0};
            const int shift = kShift[format >> 4 & 3];
            const std::int64_t gain = s16(voice_[kGain]);
            value = static_cast<std::int16_t>((gain * raw(format) >> shift) + (std::int64_t{c1} * y1_ >> shift) +
                                              (std::int64_t{c2} * y2_ >> shift));
            ++at_;
        }
        y2_ = y1_;
        y1_ = value;
        if (at_ == end_ + past_end) finish();
        return value;
    }

private:
    [[nodiscard]] int byte(std::uint32_t at) const { return at < aram_.size() ? aram_[at] : 0; }
    [[nodiscard]] int raw(std::uint16_t format) const {
        if ((format >> 2 & 3) != 2) return 0;  // samples the CPU would write by hand
        switch (format & 3) {
            case 0: return (byte(at_ >> 1) >> ((at_ & 1) ? 0 : 4)) & 15;
            case 1: return byte(at_);
            default: return s16(static_cast<std::uint16_t>(byte(at_ * 2) << 8 | byte(at_ * 2 + 1)));
        }
    }
    void finish() {
        at_ = start_;
        if (!voice_[kLooping]) {
            source_.running = 0;
            stopped_ = true;
            return;
        }
        predictor_ = voice_[kLoopPredictor] & 0x7F;
        if (source_.stream == 1) {  // the CPU refills the buffer: the sound just goes on
            if (source_.loops) ++*source_.loops;
        } else {
            y1_ = s16(voice_[kLoopHistory]);
            y2_ = s16(voice_[kLoopHistory + 1]);
        }
    }

    std::span<const std::uint8_t> aram_;
    Source source_;
    std::uint16_t* voice_;
    std::uint32_t start_, end_, at_;
    std::uint16_t predictor_;
    int y1_, y2_;
    bool stopped_ = false;
};

// Between the second and third of four samples, `fraction` / 65536 of the way (Catmull-Rom).
inline std::int16_t cubic(const std::array<std::int16_t, 4>& s, std::uint32_t fraction) {
    const float t = static_cast<float>(fraction) / 65536.0f;
    const float a = s[0], b = s[1], c = s[2], d = s[3];
    const float value = b + 0.5f * t * (c - a + t * (2.0f * a - 5.0f * b + 4.0f * c - d + t * (3.0f * (b - c) + d - a)));
    return clamp16(static_cast<std::int64_t>(value));
}

// The next samples of a voice at the mixer's rate. `resampler`: 0 four samples, 1 two, 2 at the voice's own rate.
inline void play(const Source& source, std::uint16_t resampler, std::span<std::int16_t> samples) {
    std::uint16_t* const voice = source.sound;
    SampleReader reader(source);
    std::array<std::int16_t, 4> last;
    if (resampler >= 2) {
        for (auto& sample : samples) sample = reader.next();
        std::copy_n(samples.end() - 4, 4, last.begin());
    } else {
        for (std::size_t i = 0; i < 4; ++i) last[i] = s16(voice[kLastSamples + i]);
        // More than 4 samples of input per output is out of the hardware's range.
        const std::uint32_t ratio = std::min(pair(voice + kRatio), 0x40000u);
        std::uint32_t position = voice[kFraction];
        for (auto& sample : samples) {
            for (position += ratio; position >= 0x10000; position -= 0x10000) last = {last[1], last[2], last[3], reader.next()};
            sample = resampler == 0
                         ? cubic(last, position)
                         : static_cast<std::int16_t>((last[0] * std::int64_t{0x10000 - position} + last[1] * std::int64_t{position}) >> 16);
        }
        voice[kFraction] = static_cast<std::uint16_t>(position);
    }
    for (std::size_t i = 0; i < 4; ++i) voice[kLastSamples + i] = u16(last[i]);
    reader.save();
}

}  // namespace ezy::gc::ax
