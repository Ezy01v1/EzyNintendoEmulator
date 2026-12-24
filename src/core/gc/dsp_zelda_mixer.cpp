#include "gc/dsp_zelda_mixer.hpp"

#include <algorithm>
#include <type_traits>

namespace ezy::gc {

namespace {

// Word offsets in a voice's block. "32" ones take two words, the high one first.
constexpr std::size_t kEnabled = 0x00, kDone = 0x01, kRatio = 0x02, kReset = 0x04, kEndReached = 0x05, kConstant = 0x06,
                      kChannels = 0x08, kPosition = 0x28, kPositionReverb = 0x29, kPositionVolume = 0x2A,
                      kPositionTarget = 0x2B, kUsePosition = 0x2C, kFraction = 0x30, kAfcLeft = 0x32,
                      kConstantSample = 0x33, kAt32 = 0x34, kBeforeLoop = 0x36, kAram32 = 0x38, kRemaining32 = 0x3A,
                      kLastRaw = 0x3C, kBiquadHistory = 0x54, kAfcSamples = 0x58, kLowPassHistory = 0x68,
                      kSource = 0x80, kLooping = 0x81, kLoopHistory = 0x82, kFilters = 0x84, kEndRequested = 0x85,
                      kLoopAddress32 = 0x88, kLoopStart32 = 0x8A, kBase32 = 0x8C, kBiquad = 0xA4, kLowPass = 0xA8;
constexpr std::size_t kChannelCount = 6, kChannelWords = 4;
constexpr std::size_t kAfcBlock = 16;

enum Source : std::uint16_t {
    Square = 0, Saw = 1, Square25 = 3, Pattern1 = 4, AfcLow = 5, Pattern0 = 7, Pcm8 = 8, AfcHigh = 9,
    Pattern0Modulated = 10, Pattern2 = 11, Pattern3 = 12, Pcm16 = 16, MainMemory = 33
};

std::int16_t clamp16(std::int64_t v) { return static_cast<std::int16_t>(std::clamp<std::int64_t>(v, -32768, 32767)); }
std::int16_t s16(std::int64_t v) { return static_cast<std::int16_t>(v); }
std::uint16_t u16(std::int64_t v) { return static_cast<std::uint16_t>(v); }
std::uint32_t get32(const std::uint16_t* words) { return std::uint32_t{words[0]} << 16 | words[1]; }
void set32(std::uint16_t* words, std::uint32_t value) {
    words[0] = static_cast<std::uint16_t>(value >> 16);
    words[1] = static_cast<std::uint16_t>(value);
}

// Volumes are 0.16 here: 0x7FFF is a half.
template <class Bus>
void mix_ramp(Bus& to, const Bus& from, std::int16_t volume, std::int16_t change) {
    if (!volume && !change) return;
    std::int64_t v = volume * std::int64_t{65536};
    const std::int64_t step = change * std::int64_t{65536} / static_cast<std::int64_t>(to.size());
    for (std::size_t i = 0; i < to.size(); ++i, v += step) to[i] = clamp16(to[i] + ((v >> 16) * from[i] >> 16));
}
// 1.15.
template <class Bus>
void mix(Bus& to, const std::int16_t* from, std::int32_t volume) {
    for (std::size_t i = 0; i < to.size(); ++i) to[i] = clamp16(to[i] + (from[i] * std::int64_t{volume} >> 15));
}
template <class Bus>
void scale(Bus& bus, std::uint16_t volume, int shift) {
    for (auto& sample : bus) sample = clamp16(std::int64_t{sample} * volume >> shift);
}

}  // namespace

std::uint16_t ZeldaMixer::read16(std::uint32_t address) const {
    address &= 0x3FFFFFFF;
    if (std::uint64_t{address} + 2 > mem1_.size()) return 0;
    return static_cast<std::uint16_t>(mem1_[address] << 8 | mem1_[address + 1]);
}

template <std::size_t N, class T>
void ZeldaMixer::read(std::uint32_t address, std::array<T, N>& words) const {
    for (std::uint32_t i = 0; i < N; ++i) words[i] = static_cast<T>(read16(address + i * 2));
}

void ZeldaMixer::write(std::uint32_t address, const std::uint16_t* words, std::size_t count) {
    address &= 0x3FFFFFFF;
    if (std::uint64_t{address} + count * 2 > mem1_.size()) return;
    writes_.note(address, count * 2);
    for (std::size_t i = 0; i < count; ++i) {
        mem1_[address + i * 2] = static_cast<std::uint8_t>(words[i] >> 8);
        mem1_[address + i * 2 + 1] = static_cast<std::uint8_t>(words[i]);
    }
}

void ZeldaMixer::write(std::uint32_t address, const Bus& bus) {
    std::array<std::uint16_t, kSamples> words;
    std::ranges::transform(bus, words.begin(), [](std::int16_t v) { return static_cast<std::uint16_t>(v); });
    write(address, words.data(), words.size());
}

void ZeldaMixer::start(bool loud) {
    const auto writes = writes_;
    *this = ZeldaMixer(mem1_, aram_);
    writes_ = writes;
    loud_ = loud;
}

void ZeldaMixer::set_up(std::uint32_t voices, std::uint32_t tables, std::uint32_t afc, std::uint32_t reverbs) {
    voices_ = voices;
    reverbs_ = reverbs;
    read(tables, resampling_);
    read(tables + 0x200, patterns_);
    read(tables + 0x400, sines_);
    read(afc, afc_);
}

void ZeldaMixer::set_output(std::uint16_t volume, std::uint32_t left, std::uint32_t right) {
    volume_ = volume;
    left_ = left;
    right_ = right;
}

// The buses by their address in the DSP's data memory, which is how games name them.
ZeldaMixer::Bus* ZeldaMixer::bus_at(std::uint16_t dsp_address) {
    switch (dsp_address) {
        case 0x0D00: return &buses_[FrontLeft];
        case 0x0D60: return &buses_[FrontRight];
        case 0x0F40: return &buses_[BackLeft];
        case 0x0CA0: return &buses_[BackRight];
        case 0x0E80: return &buses_[FrontLeftReverb];
        case 0x0EE0: return &buses_[FrontRightReverb];
        case 0x0C00: return &buses_[BackLeftReverb];
        case 0x0C50: return &buses_[BackRightReverb];
        case 0x0DC0: return &buses_[Reverb0];
        case 0x0E20: return &buses_[Reverb1];
        case 0x09A0: return &buses_[Extra0];
        case 0x0FA0: return &buses_[Extra1];
        case 0x0B00: return &buses_[Extra2];
        default: return nullptr;
    }
}

void ZeldaMixer::begin_frame() {
    buses_[FrontLeft].fill(0);
    buses_[FrontRight].fill(0);
    scale(buses_[BackLeft], 0x6784, 15);
    scale(buses_[BackRight], 0x6784, 15);

    read_reverbs();
    // The back reverbs go out of phase into the other side: 0xB820 is -0.56, the ratio between
    // the two coefficients of a Pro Logic II encoder's back channels.
    constexpr std::int32_t same = 0x7FFF, other = 0xB820 - 0x10000;
    mix(buses_[FrontLeftReverb], buses_[BackLeftReverb].data(), same);
    mix(buses_[FrontRightReverb], buses_[BackLeftReverb].data(), other);
    mix(buses_[FrontLeftReverb], buses_[BackRightReverb].data(), other);
    mix(buses_[FrontRightReverb], buses_[BackRightReverb].data(), same);
    buses_[BackLeftReverb].fill(0);
    buses_[BackRightReverb].fill(0);

    // Patterns 2 and 3 are noise: each frame makes the next one. Only the low 32 bits count.
    std::int16_t* noise = &patterns_[0x80];
    std::int64_t y2 = noise[0x3E], y1 = noise[0x3F];
    for (std::size_t i = 0; i < 0x40; ++i) {
        const std::int64_t old = noise[i];
        noise[i] = s16((i & 1 ? 2 * (y2 * y1 + old * 65536) : y2 * y1 - old * 65536) >> 16);
        y2 = y1;
        y1 = old;
    }
    std::int16_t* ramp = &patterns_[0xC0];
    const std::int64_t last2 = ramp[0x3E], last = ramp[0x3F];
    const std::int64_t step = ((ramp[0] + ((last * last2 + last2 * 65536 + last) >> 16)) & 0x1FF) | 0x2000;
    for (std::int64_t i = 0; i < 0x40; ++i) ramp[i] = s16(last + (i + 1) * step);
}

void ZeldaMixer::end_frame() {
    scale(buses_[FrontLeft], volume_, 12);
    scale(buses_[FrontRight], volume_, 12);
    write(left_, buses_[FrontLeft]);
    write(right_, buses_[FrontRight]);
    left_ += kSamples * 2;
    right_ += kSamples * 2;
    write_reverbs();
}

namespace {
// A reverb's block: flags (0: off; bit 0: filter before mixing, bit 1: after), the frames in its
// ring, the ring's address, two destinations (bus, volume) and an 8-tap filter.
constexpr std::uint32_t kReverbBytes = 32;
constexpr std::size_t kReverbFlags = 0, kReverbFrames = 1, kReverbRing32 = 2, kReverbTo = 4, kReverbFilter = 8;
}  // namespace

void ZeldaMixer::read_reverbs() {
    if (!reverbs_) return;
    constexpr std::array<BusName, 4> kBus = {Reverb0, Reverb1, FrontLeftReverb, FrontRightReverb};
    for (std::uint32_t r = 0; r < 4; ++r) {
        std::array<std::uint16_t, kReverbBytes / 2> block;
        read(reverbs_ + r * kReverbBytes, block);
        if (!block[kReverbFlags]) continue;
        // The last 8 samples of the frame before come first, for the filter.
        std::array<std::int16_t, 8 + kSamples> samples;
        std::ranges::copy(reverb_last_[r], samples.begin());
        const std::uint32_t ring = get32(&block[kReverbRing32]) + reverb_frames_[r] * std::uint32_t{kSamples * 2};
        for (std::uint32_t i = 0; i < kSamples; ++i) samples[8 + i] = s16(read16(ring + i * 2));
        std::copy_n(samples.begin() + kSamples, 8, reverb_last_[r].begin());

        const auto filter = [&] {
            for (std::size_t i = 0; i < kSamples; ++i) {
                std::int64_t sum = 0;
                for (std::size_t tap = 0; tap < 8; ++tap) sum += std::int64_t{samples[i + tap]} * s16(block[kReverbFilter + tap]);
                samples[i] = clamp16(sum >> 15);
            }
        };
        if (block[kReverbFlags] & 1) filter();
        for (std::size_t to = kReverbTo; to < kReverbTo + 4; to += 2)
            if (Bus* bus = bus_at(block[to])) mix(*bus, samples.data(), block[to + 1]);
        if (block[kReverbFlags] & 2) filter();
        std::copy_n(samples.begin(), kSamples, buses_[kBus[r]].begin());
    }
}

void ZeldaMixer::write_reverbs() {
    if (!reverbs_) return;
    constexpr std::array<BusName, 4> kBus = {Reverb0, Reverb1, FrontLeftReverb, FrontRightReverb};
    for (std::uint32_t r = 0; r < 4; ++r) {
        std::array<std::uint16_t, kReverbBytes / 2> block;
        read(reverbs_ + r * kReverbBytes, block);
        if (!block[kReverbFlags]) continue;
        write(get32(&block[kReverbRing32]) + reverb_frames_[r] * std::uint32_t{kSamples * 2}, buses_[kBus[r]]);
        const std::uint32_t frames = block[kReverbFrames];
        reverb_frames_[r] = frames ? static_cast<std::uint16_t>((reverb_frames_[r] + 1u) % frames) : std::uint16_t{0};
    }
}

void ZeldaMixer::add_voice(std::uint32_t index) {
    const std::uint32_t address = voices_ + index * std::uint32_t{kVoiceWords * 2};
    if (!read16(address + kEnabled * 2) || read16(address + kDone * 2)) return;
    Voice voice;
    read(address, voice);

    Bus samples;
    load_samples(voice, samples);

    if (const std::int64_t coefficient = voice[kLowPass]) {
        std::int64_t y1 = voice[kReset] ? 0 : s16(voice[kLowPassHistory]);
        std::int64_t x1 = voice[kReset] ? 0 : s16(voice[kLowPassHistory + 1]);
        for (auto& sample : samples) {
            const std::int64_t x = sample;
            sample = clamp16(((x - x1) * coefficient >> 7) + y1);
            y1 = sample;
            x1 = x;
        }
        voice[kLowPassHistory] = u16(y1);
        voice[kLowPassHistory + 1] = u16(x1);
    }

    const std::int64_t b1 = s16(voice[kBiquad]), b2 = s16(voice[kBiquad + 1]), a1 = s16(voice[kBiquad + 2]),
                       a2 = s16(voice[kBiquad + 3]);
    if ((voice[kFilters] & 0x20) && (a2 || a1 || b2 || b1 != 0x7FFF)) {
        std::uint16_t* h = &voice[kBiquadHistory];
        std::int64_t x1 = s16(h[0]), x2 = s16(h[1]), y1 = s16(h[2]), y2 = s16(h[3]);
        for (auto& sample : samples) {
            const std::int64_t x = sample;
            sample = clamp16((b1 * x1 + b2 * x2 + a1 * y1 + a2 * y2) >> 15);
            x2 = x1;
            x1 = x;
            y2 = y1;
            y1 = sample;
        }
        h[0] = u16(x1);
        h[1] = u16(x2);
        h[2] = u16(y1);
        h[3] = u16(y2);
    }

    if (voice[kUsePosition]) mix_position(voice, samples);
    else mix_channels(voice, samples);

    if (!voice[kConstant]) voice[kReset] = 0;
    write(address, voice.data(), kStoredWords);
}

void ZeldaMixer::mix_position(Voice& voice, const Bus& samples) {
    const std::int32_t volume = s16(voice[kPositionVolume]);
    std::int32_t target = s16(voice[kPositionTarget]);
    if (voice[kEndRequested]) {
        target = volume / 2;
        voice[kPositionTarget] = u16(target);
        if (!target) voice[kDone] = 1;
    }
    // Each axis has 128 steps, 0 for the right and the back. The sines keep the power equal.
    const std::size_t x = voice[kPosition] >> 8 & 0x7F, y = voice[kPosition] & 0x7F;
    const std::int32_t left = sines_[x ^ 0x7F], right = sines_[x], front = sines_[y ^ 0x7F], back = sines_[y];
    const int shift = loud_ ? 15 : 16;
    const std::int64_t change = s16(target - volume), reverb = s16(voice[kPositionReverb]);
    const auto to = [&](BusName bus, std::int32_t side, std::int32_t depth, bool wet) {
        const std::int64_t place = s16(std::int64_t{side} * depth >> shift);
        std::int64_t from = s16(place * volume >> shift), by = s16(place * change >> shift);
        if (wet) {
            from = from * reverb >> shift;
            by = by * reverb >> shift;
        }
        mix_ramp(buses_[bus], samples, s16(from), s16(by));
    };
    to(FrontLeft, left, 0x7FFF, false);
    to(FrontRight, right, 0x7FFF, false);
    if (reverb) {
        to(FrontLeftReverb, left, front, true);
        to(BackLeftReverb, left, back, true);
        to(FrontRightReverb, right, front, true);
        to(BackRightReverb, right, back, true);
    }
    voice[kPositionVolume] = voice[kPositionTarget];
}

// Each channel: the bus, the target volume, the current one, and a word not used here.
void ZeldaMixer::mix_channels(Voice& voice, const Bus& samples) {
    const auto channel = [&](std::size_t i) { return &voice[kChannels + i * kChannelWords]; };
    if (voice[kEndRequested]) {
        bool silent = true;
        for (std::size_t i = 0; i < kChannelCount; ++i) {
            channel(i)[1] = u16(s16(channel(i)[2]) / 2);
            silent = silent && !channel(i)[1];
        }
        if (silent) voice[kDone] = 1;
    }
    for (std::size_t i = 0; i < kChannelCount; ++i) {
        std::uint16_t* c = channel(i);
        if (!c[0]) continue;
        if (Bus* bus = bus_at(c[0])) mix_ramp(*bus, samples, s16(c[2]), s16(s16(c[1]) - s16(c[2])));
        c[2] = c[1];  // also with no such bus, or the voice would never fade out
    }
}

void ZeldaMixer::load_samples(Voice& voice, Bus& samples) {
    if (voice[kConstant]) {
        samples.fill(s16(voice[kConstantSample]));
        return;
    }
    const std::uint32_t ratio = voice[kRatio];
    const std::uint16_t source = voice[kSource];
    switch (source) {
        case Square:
        case Square25: {
            const int shift = source == Square ? 1 : 2;  // the low part lasts 1/2 or 3/4
            std::uint32_t at = std::uint32_t{voice[kFraction]} << shift;
            for (auto& sample : samples) {
                sample = (at >> 16 & ((1u << shift) - 1)) ? std::int16_t{-0x4000} : std::int16_t{0x4000};
                at += ratio << (shift - 1);
            }
            voice[kFraction] = static_cast<std::uint16_t>(at >> shift);
            return;
        }
        case Saw: {
            std::uint32_t at = voice[kFraction];
            for (auto& sample : samples) {
                sample = s16(at);
                at += ratio >> 1;
            }
            voice[kFraction] = static_cast<std::uint16_t>(at);
            return;
        }
        case Pattern0: return read_pattern(voice, samples, 0, false);
        case Pattern0Modulated: return read_pattern(voice, samples, 0, true);
        case Pattern1: return read_pattern(voice, samples, 1, false);
        case Pattern2: return read_pattern(voice, samples, 2, false);
        case Pattern3: return read_pattern(voice, samples, 3, false);
        case Pcm8:
        case Pcm16:
        case AfcLow:
        case AfcHigh:
        case MainMemory: break;
        default: samples.fill(0); return;
    }

    Raw raw{};
    for (std::size_t i = 0; i < kKept; ++i) raw[i] = s16(voice[kLastRaw + i]);
    const std::size_t count = (voice[kFraction] + kSamples * ratio) >> 12;
    const std::span<std::int16_t> room = std::span(raw).subspan(kKept);
    if (source == Pcm8) read_pcm<std::int8_t>(voice, room.first(count));
    else if (source == Pcm16) read_pcm<std::int16_t>(voice, room.first(count));
    else if (source == MainMemory) read_main_memory(voice, room.first(count));
    else read_afc(voice, room, count);
    resample(voice, raw, samples);
}

void ZeldaMixer::read_pattern(Voice& voice, Bus& samples, std::size_t pattern, bool modulated) {
    constexpr std::uint32_t wrap = (0x40u << 16) - 1;
    const std::uint32_t ratio = voice[kRatio];
    std::uint32_t at = (std::uint32_t{voice[kFraction]} << 6) & wrap;
    for (std::size_t i = 0; i < kSamples; ++i) {
        samples[i] = patterns_[pattern * 0x40 + (at >> 16)];
        at += ratio << 5;
        if (modulated) at += static_cast<std::uint32_t>(std::int64_t{buses_[BackRight][i]} * ratio >> 10);
        at &= wrap;
    }
    voice[kFraction] = static_cast<std::uint16_t>(at >> 6);
}

// For PCM the loop goes from the sample "loop address" to the sample "loop start".
template <class Sample>
void ZeldaMixer::read_pcm(Voice& voice, std::span<std::int16_t> out) const {
    const auto go_to = [&](std::uint32_t sample) {
        set32(&voice[kAt32], sample);
        set32(&voice[kRemaining32], get32(&voice[kLoopStart32]) - sample);
        set32(&voice[kAram32], get32(&voice[kBase32]) + sample * std::uint32_t{sizeof(Sample)});
    };
    if (voice[kReset]) go_to(get32(&voice[kAt32]));
    voice[kEndReached] = 0;
    while (!out.empty()) {
        if (!get32(&voice[kRemaining32])) {
            if (voice[kLooping]) go_to(get32(&voice[kLoopAddress32]));
            if (!voice[kLooping] || !get32(&voice[kRemaining32])) {  // the end, or an empty loop
                std::ranges::fill(out, std::int16_t{0});
                voice[kDone] = 1;
                return;
            }
        }
        const std::uint32_t remaining = get32(&voice[kRemaining32]);
        std::uint32_t at = get32(&voice[kAram32]);
        const auto count = std::min(remaining, static_cast<std::uint32_t>(out.size()));
        for (std::uint32_t i = 0; i < count; ++i, at += sizeof(Sample)) {
            if constexpr (std::is_same_v<Sample, std::int8_t>) out[i] = s16(aram8(at) << 8);
            else out[i] = s16(aram8(at) << 8 | aram8(at + 1));
        }
        set32(&voice[kRemaining32], remaining - count);
        set32(&voice[kAram32], at);
        out = out.subspan(count);
    }
    voice[kEndReached] = !get32(&voice[kRemaining32]);
}

// Decodes blocks from the voice's place in ARAM. The last two of its kept samples are the
// history the next block needs.
void ZeldaMixer::decode_afc(Voice& voice, std::int16_t* out, std::size_t blocks) const {
    const bool high = voice[kSource] == AfcHigh;
    std::uint32_t at = get32(&voice[kAram32]);
    std::int64_t y2 = s16(voice[kAfcSamples + 14]), y1 = s16(voice[kAfcSamples + 15]);
    for (; blocks; --blocks) {
        const std::uint8_t header = aram8(at++);
        const std::int64_t delta = s16(std::int64_t{1} << (header >> 4));
        const std::int64_t c1 = afc_[(header & 15) * 2u], c2 = afc_[(header & 15) * 2u + 1];
        const unsigned bits = high ? 4 : 2;
        std::uint8_t byte = 0;
        for (unsigned i = 0; i < kAfcBlock; ++i) {
            if (i * bits % 8 == 0) byte = aram8(at++);
            const std::int64_t code = s16((byte >> (8 - bits)) << (16 - bits)) >> 1;
            byte = static_cast<std::uint8_t>(byte << bits);
            const std::int16_t sample = clamp16((delta * code + y1 * c1 + y2 * c2) >> 11);
            *out++ = sample;
            y2 = y1;
            y1 = sample;
        }
    }
    set32(&voice[kAram32], at);
    voice[kAfcSamples + 14] = u16(y2);
    voice[kAfcSamples + 15] = u16(y1);
}

// `room` has space for the blocks the last sample is in. For AFC the loop goes from the sample
// "loop address" to "loop start", the length.
void ZeldaMixer::read_afc(Voice& voice, std::span<std::int16_t> room, std::size_t count) const {
    std::uint16_t* kept = &voice[kAfcSamples];  // the last decoded block, of which kAfcLeft were not used
    if (voice[kReset]) {
        kept[14] = kept[15] = 0;
        voice[kAfcLeft] = 0;
        set32(&voice[kRemaining32], get32(&voice[kLoopStart32]));
        set32(&voice[kAram32], get32(&voice[kBase32]));
    }
    std::int16_t* out = room.data();
    while (true) {
        const std::size_t left = std::min<std::size_t>(voice[kAfcLeft], kAfcBlock);
        const std::size_t reused = std::min(left, count);
        for (std::size_t i = 0; i < reused; ++i) *out++ = s16(kept[kAfcBlock - left + i]);
        voice[kAfcLeft] = static_cast<std::uint16_t>(left - reused);
        count -= reused;
        if (!count) return;

        const std::uint32_t remaining = get32(&voice[kRemaining32]);
        if (count <= remaining) {
            const std::size_t blocks = (count + kAfcBlock - 1) / kAfcBlock, decoded = blocks * kAfcBlock;
            const auto used = std::min<std::uint32_t>(static_cast<std::uint32_t>(decoded), remaining);
            voice[kAfcLeft] = static_cast<std::uint16_t>(used - count);
            set32(&voice[kRemaining32], remaining - used);
            decode_afc(voice, out, blocks);
            if (voice[kAfcLeft]) {
                // They are kept at the end of the block, even if the sound ends inside it.
                const std::size_t past_end = decoded - used;
                for (std::size_t i = kAfcBlock; i-- > past_end;) kept[i] = u16(out[decoded - kAfcBlock + i - past_end]);
            }
            return;
        }
        if (remaining) {
            decode_afc(voice, out, (remaining + kAfcBlock - 1) / kAfcBlock);
            out += remaining;
            count -= remaining;
        }
        if (!voice[kLooping]) {
            std::fill_n(out, count, std::int16_t{0});
            set32(&voice[kRemaining32], 0);
            voice[kDone] = 1;
            return;
        }
        const std::uint32_t loop = get32(&voice[kLoopAddress32]), length = get32(&voice[kLoopStart32]);
        if (loop >= length) {  // an empty loop
            std::fill_n(out, count, std::int16_t{0});
            voice[kDone] = 1;
            return;
        }
        // The source's number is also the bytes of a block.
        set32(&voice[kAram32], get32(&voice[kBase32]) + loop / kAfcBlock * voice[kSource]);
        kept[15] = voice[kLoopHistory];
        kept[14] = voice[kLoopHistory + 1];
        std::array<std::int16_t, kAfcBlock> block;
        decode_afc(voice, block.data(), 1);
        std::ranges::transform(block, kept, [](std::int16_t v) { return static_cast<std::uint16_t>(v); });
        const std::uint32_t skipped = loop % kAfcBlock;
        const std::uint32_t usable = std::min<std::uint32_t>(kAfcBlock - skipped, length - loop);
        // A loop that ends inside its first block: what can be used goes to the end of the block.
        for (std::uint32_t i = 0; i < usable; ++i)
            kept[kAfcBlock - usable + i] = u16(block[skipped + i]);
        voice[kAfcLeft] = static_cast<std::uint16_t>(usable);
        set32(&voice[kRemaining32], length - loop - usable);
    }
}

// 16-bit samples in main memory, for streams. Only the high words of the position and of the
// loop's start count here. The loop is at an address of its own; the voice's base address is
// not written back, so a loop elsewhere than at the base is up to the CPU to follow.
void ZeldaMixer::read_main_memory(Voice& voice, std::span<std::int16_t> out) const {
    const auto copy = [&](std::uint32_t address, std::span<std::int16_t> to) {
        for (std::uint32_t i = 0; i < to.size(); ++i) to[i] = s16(read16(address + i * 2));
    };
    const std::uint32_t address = get32(&voice[kBase32]) + voice[kAt32] * 2u;
    const std::uint32_t remaining = get32(&voice[kRemaining32]);
    if (out.size() > remaining) {
        copy(address, out.first(remaining));
        std::ranges::fill(out.subspan(remaining), remaining ? out[remaining - 1] : std::int16_t{0});
        voice[kAt32] = static_cast<std::uint16_t>(voice[kAt32] + remaining);
        set32(&voice[kRemaining32], 0);
        voice[kDone] = 1;
        return;
    }
    set32(&voice[kRemaining32], remaining - static_cast<std::uint32_t>(out.size()));
    const auto before = static_cast<std::uint16_t>(voice[kLoopStart32] - voice[kAt32]);
    voice[kBeforeLoop] = before;
    if (out.size() <= before) {
        copy(address, out);
        voice[kAt32] = static_cast<std::uint16_t>(voice[kAt32] + out.size());
        return;
    }
    const std::uint32_t loop = get32(&voice[kLoopAddress32]);
    copy(address, out.first(before));
    copy(loop, out.subspan(before));
    voice[kAt32] = static_cast<std::uint16_t>(out.size() - before);
}

void ZeldaMixer::resample(Voice& voice, const Raw& raw, Bus& samples) const {
    const std::uint32_t ratio = voice[kRatio];
    std::uint32_t at = voice[kFraction];
    for (auto& sample : samples) {
        if (ratio >= 4 << 12) {  // too fast to interpolate
            at += ratio;
            sample = raw[at >> 12];
            continue;
        }
        const std::int16_t* coefficients = &resampling_[(at & 0xFFF) >> 6 << 2];
        std::int64_t sum = 0;
        for (std::size_t i = 0; i < 4; ++i) sum += std::int64_t{coefficients[i]} * raw[(at >> 12) + i];
        sample = clamp16(sum >> 15);
        at += ratio;
    }
    for (std::size_t i = 0; i < kKept; ++i) voice[kLastRaw + i] = u16(raw[(at >> 12) + i]);
    voice[kConstantSample] = u16(samples.back());
    voice[kFraction] = static_cast<std::uint16_t>(at & 0xFFF);
}

}  // namespace ezy::gc
