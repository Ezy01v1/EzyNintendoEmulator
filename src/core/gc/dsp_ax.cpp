#include "gc/dsp_ax.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>

#include "gc/gekko/gekko.hpp"
#include "gc/memory.hpp"

namespace ezy::gc {

namespace {

constexpr std::uint32_t kFirstVersion = 0x4E8A8B21;
constexpr std::uint32_t kInit = 0xDCD10000, kResumed = 0xDCD10001, kYield = 0xDCD10002;
constexpr std::uint32_t kListPrefix = 0xBABE0000;
constexpr std::uint32_t kBusBytes = AxMicrocode::kSamples * 4;

// Word offsets in a voice's parameter block.
constexpr std::size_t kNext = 0, kResampler = 4, kMixerControl = 6, kRunning = 7, kStream = 8, kMixer = 9,
                      kUpdateCounts = 34, kUpdates = 39, kLastMixed = 41, kEnvelope = 50, kLooping = 55, kFormat = 56,
                      kLoopAddress = 57, kEndAddress = 59, kAddress = 61, kCoefficients = 63, kGain = 79, kPredictor = 80,
                      kHistory = 81, kRatio = 83, kFraction = 85, kLastSamples = 86, kLoopPredictor = 90,
                      kLoopHistory = 91, kLowPass = 93, kLoopCounter = 97, kFirstLoopCounter = 93;

// Where each bus (main, aux A, aux B; left, right, surround) has its volume and, below, the
// last sample mixed into it, which the CPU fades out when it drops the voice.
constexpr std::array<std::size_t, 9> kVolume = {kMixer,     kMixer + 2,  kMixer + 14, kMixer + 4, kMixer + 6,
                                                kMixer + 16, kMixer + 8, kMixer + 10, kMixer + 12};
constexpr std::array<std::size_t, 9> kLast = {kLastMixed,     kLastMixed + 3, kLastMixed + 6, kLastMixed + 1, kLastMixed + 4,
                                              kLastMixed + 7, kLastMixed + 2, kLastMixed + 5, kLastMixed + 8};

std::int16_t clamp16(std::int64_t value) { return static_cast<std::int16_t>(std::clamp<std::int64_t>(value, -32768, 32767)); }
std::int16_t s16(std::uint16_t value) { return static_cast<std::int16_t>(value); }
std::uint16_t u16(int value) { return static_cast<std::uint16_t>(value); }
std::uint32_t pair(const std::uint16_t* words) { return std::uint32_t{words[0]} << 16 | words[1]; }

// The DSP's accelerator: reads a voice's samples from ARAM and decodes them. Addresses count
// samples: nibbles for ADPCM (whose frames are 16 nibbles, the first two a header), bytes or
// 16-bit words for PCM.
class SampleReader {
public:
    SampleReader(std::span<const std::uint8_t> aram, std::uint16_t* voice, std::size_t loop_counter)
        : aram_(aram),
          voice_(voice),
          loop_counter_(loop_counter),
          start_(pair(voice + kLoopAddress) & 0x3FFFFFFF),
          end_(pair(voice + kEndAddress) & 0x3FFFFFFF),
          at_(pair(voice + kAddress) & 0xBFFFFFFF),
          predictor_(voice[kPredictor] & 0x7F),
          y1_(s16(voice[kHistory])),
          y2_(s16(voice[kHistory + 1])) {}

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
            voice_[kRunning] = 0;
            stopped_ = true;
            return;
        }
        predictor_ = voice_[kLoopPredictor] & 0x7F;
        if (voice_[kStream] == 1) {  // the CPU refills the buffer: the sound just goes on
            ++voice_[loop_counter_];
        } else {
            y1_ = s16(voice_[kLoopHistory]);
            y2_ = s16(voice_[kLoopHistory + 1]);
        }
    }

    std::span<const std::uint8_t> aram_;
    std::uint16_t* voice_;
    std::size_t loop_counter_;
    std::uint32_t start_, end_, at_;
    std::uint16_t predictor_;
    int y1_, y2_;
    bool stopped_ = false;
};

// Between the second and third of four samples, `fraction` / 65536 of the way (Catmull-Rom).
std::int16_t cubic(const std::array<std::int16_t, 4>& s, std::uint32_t fraction) {
    const float t = static_cast<float>(fraction) / 65536.0f;
    const float a = s[0], b = s[1], c = s[2], d = s[3];
    const float value = b + 0.5f * t * (c - a + t * (2.0f * a - 5.0f * b + 4.0f * c - d + t * (3.0f * (b - c) + d - a)));
    return clamp16(static_cast<std::int64_t>(value));
}

}  // namespace

bool AxMicrocode::known(std::uint32_t crc) {
    static constexpr std::array<std::uint32_t, 7> kVersions = {0xDD7E72D5, 0x3AD3B7AC, 0x3DAF59B9, kFirstVersion,
                                                               0x07F88145, 0xE2136399, 0x3389A79E};
    return std::ranges::find(kVersions, crc) != kVersions.end();
}

void AxMicrocode::start(std::uint32_t crc) {
    first_version_ = crc == kFirstVersion;
    state_ = State::ListSize;
    compressor_ = 0;
    main_ = aux_a_ = aux_b_ = {};
    send_(kInit, 0);
}

void AxMicrocode::receive(std::uint32_t mail) {
    switch (state_) {
        case State::ListSize:
            if ((mail & 0xFFFF0000) != kListPrefix) return;  // as Dolphin: not for this state
            list_words_ = mail & 0xFFFF;
            state_ = State::ListAddress;
            return;
        case State::ListAddress:
            run_list(mail, list_words_);
            state_ = State::NextTask;
            send_(kYield, kListCycles);
            return;
        case State::NextTask:
            switch (mail & 0xFFFF) {  // the microcode does not look at the prefix
                case 0:
                    state_ = State::ListSize;
                    send_(kResumed, 0);
                    return;
                case 1:
                    throw BusError("DSP microcode (AX): switching to another microcode is not modeled",
                                   Memory::mmio_block_base(MmioBlock::Dsp) + 0x02);
                case 2: reset_(); return;
                case 3: state_ = State::ListSize; return;
                default: return;
            }
    }
}

std::uint16_t AxMicrocode::read16(std::uint32_t address) const {
    address &= 0x3FFFFFFF;
    if (std::uint64_t{address} + 2 > mem1_.size()) return 0;
    return static_cast<std::uint16_t>(mem1_[address] << 8 | mem1_[address + 1]);
}

std::int32_t AxMicrocode::read32(std::uint32_t address) const {
    return static_cast<std::int32_t>(std::uint32_t{read16(address)} << 16 | read16(address + 2));
}

void AxMicrocode::write(std::uint32_t address, std::span<const std::uint8_t> bytes) {
    address &= 0x3FFFFFFF;
    if (address + std::uint64_t{bytes.size()} > mem1_.size()) return;
    writes_.note(address, bytes.size());
    std::ranges::copy(bytes, mem1_.begin() + address);
}

void AxMicrocode::upload(std::uint32_t address, const Bus& bus) {
    std::array<std::uint8_t, kBusBytes> bytes;
    for (std::size_t i = 0; i < kSamples; ++i) {
        const auto value = static_cast<std::uint32_t>(bus[i]);
        for (std::size_t b = 0; b < 4; ++b) bytes[i * 4 + b] = static_cast<std::uint8_t>(value >> (24 - 8 * b));
    }
    write(address, bytes);
}

AxMicrocode::Bus AxMicrocode::download(std::uint32_t address) const {
    Bus bus;
    for (std::uint32_t i = 0; i < kSamples; ++i) bus[i] = read32(address + i * 4);
    return bus;
}

void AxMicrocode::load_list(std::uint32_t address, std::uint32_t words) {
    list_.resize(words);
    for (std::uint32_t i = 0; i < words; ++i) list_[i] = read16(address + i * 2);
}

void AxMicrocode::run_list(std::uint32_t address, std::uint32_t words) {
    // A list that keeps chaining to others would never end.
    constexpr int kMostLists = 64;
    int lists = 1;
    load_list(address, words);
    std::size_t at = 0;
    const auto word = [&]() -> std::uint16_t { return at < list_.size() ? list_[at++] : std::uint16_t{0}; };
    const auto pointer = [&] {
        const std::uint32_t high = word();
        return high << 16 | word();
    };
    const auto add = [](Bus& bus, const Bus& more) {
        for (std::size_t i = 0; i < kSamples; ++i) bus[i] += more[i];
    };
    std::uint32_t voices = 0;
    while (at < list_.size()) {
        switch (const auto command = word(); command) {
            case 0x00: set_up(pointer()); break;
            case 0x01: {  // the same three buses into main, aux A and aux B, each with a volume
                const std::uint32_t source = pointer();
                for (Buses* buses : {&main_, &aux_a_, &aux_b_}) {
                    const std::int64_t volume = word();
                    for (std::uint32_t b = 0; b < 3; ++b) {
                        Bus in = download(source + b * kBusBytes);
                        for (auto& sample : in) sample = static_cast<std::int32_t>(sample * volume >> 15);
                        add((*buses)[b], in);
                    }
                }
                break;
            }
            case 0x02: voices = pointer(); break;
            case 0x03: mix_voices(voices); break;
            case 0x04:
            case 0x05:
            case 0x09: {  // an aux bus to the CPU (not 09), and its effects back into main
                const Buses& aux = command == 0x04 ? aux_a_ : aux_b_;
                if (command != 0x09) {
                    if (const std::uint32_t to = pointer())
                        for (std::uint32_t b = 0; b < 3; ++b) upload(to + b * kBusBytes, aux[b]);
                }
                const std::uint32_t from = pointer();
                for (std::uint32_t b = 0; b < 3; ++b) add(main_[b], download(from + b * kBusBytes));
                break;
            }
            case 0x06: {
                const std::uint32_t to = pointer();
                for (std::uint32_t b = 0; b < 3; ++b) upload(to + b * kBusBytes, main_[b]);
                break;
            }
            case 0x07:
                main_[0] = main_[1] = download(pointer());
                main_[2] = {};
                break;
            case 0x08: at += 10; break;  // not known: only its length is
            case 0x0A:
            case 0x0B:
            case 0x0C: break;
            case 0x0D: {
                const std::uint32_t next = pointer(), length = word();
                if (++lists > kMostLists) return;
                load_list(next, length);
                at = 0;
                break;
            }
            case 0x0E: {
                const std::uint32_t surround = pointer();
                upload(surround, main_[2]);
                output(pointer());
                break;
            }
            case 0x0F: return;
            case 0x10: {  // Dolby Pro Logic II: aux B is the back pair
                const std::uint32_t to = pointer(), from = pointer();
                for (std::uint32_t b = 0; b < 2; ++b) {
                    upload(to + b * kBusBytes, aux_b_[b]);
                    aux_b_[b] = download(from + b * kBusBytes);
                }
                for (std::size_t i = 0; i < kSamples; ++i) {
                    main_[0][i] += aux_b_[0][i];
                    main_[1][i] -= aux_b_[1][i];
                }
                break;
            }
            case 0x11:
                main_[1] = download(pointer());
                for (std::size_t i = 0; i < kSamples; ++i) main_[0][i] = -main_[1][i];
                main_[2] = {};
                break;
            case 0x12: {
                const std::uint16_t threshold = word(), release = word();
                compress(threshold, release, pointer());
                break;
            }
            case 0x13: {
                const std::uint32_t aux_a = pointer(), aux_b_surround = pointer();
                for (std::uint32_t b = 0; b < 3; ++b) upload(aux_a + b * kBusBytes, aux_a_[b]);
                upload(aux_b_surround, aux_b_[2]);
                for (Bus* bus : {&main_[0], &main_[1], &aux_b_[0], &aux_b_[1]}) add(*bus, download(pointer()));
                break;
            }
            default: return;
        }
    }
}

// Each bus starts from a value and a slope: what is left of the voices the CPU dropped.
void AxMicrocode::set_up(std::uint32_t address) {
    for (Buses* buses : {&main_, &aux_a_, &aux_b_}) {
        for (Bus& bus : *buses) {
            const std::int32_t value = read32(address), slope = s16(read16(address + 4));
            address += 6;
            for (std::size_t i = 0; i < kSamples; ++i) bus[i] = value ? value + static_cast<std::int32_t>(i) * slope : 0;
        }
    }
}

AxMicrocode::Routing AxMicrocode::routing(std::uint16_t control) const {
    const auto bit = [control](int n) { return (control >> n & 1) != 0; };
    Routing r;
    if (!first_version_) {
        r[0] = {bit(0), bit(3)};
        r[1] = {bit(1), bit(3)};
        r[2] = {bit(2), bit(3)};
        r[3] = {bit(4), bit(6)};
        r[4] = {bit(5), bit(6)};
        r[5] = {bit(7), bit(8)};
        r[6] = {bit(9), bit(11)};
        r[7] = {bit(10), bit(11)};
        r[8] = {bit(12), bit(13)};
        return r;
    }
    r[0].on = r[1].on = true;
    if (bit(4)) {  // Dolby Pro Logic II
        r[6].on = r[7].on = !bit(1) && !bit(2);
        r[3].on = r[4].on = r[5].on = bit(0) && !bit(1) && !bit(2);
    } else {
        r[3].on = r[4].on = bit(0);
        r[6].on = r[7].on = bit(1);
        r[2].on = bit(2);
        r[5].on = bit(2) && bit(0);
        r[8].on = bit(2) && bit(1);
    }
    for (auto& bus : r) bus.ramp = bit(3);
    return r;
}

void AxMicrocode::mix_voices(std::uint32_t address) {
    // The list is linked through guest memory: a loop in it must not hang the emulator.
    constexpr int kMostVoices = 1024;
    // The first version's block ends with the loop counter where the others have the filter.
    const std::size_t words = first_version_ ? kFirstLoopCounter + 1 : kVoiceWords;
    for (int n = 0; address && n < kMostVoices; ++n) {
        Voice voice{};
        for (std::uint32_t i = 0; i < words; ++i) voice[i] = read16(address + i * 2);
        // Words the CPU wants changed at the start of each millisecond.
        std::uint32_t update = pair(&voice[kUpdates]);
        for (std::size_t ms = 0; ms < kSamples / kPerMs; ++ms) {
            for (std::uint32_t left = std::min<std::uint32_t>(voice[kUpdateCounts + ms], 32); left; --left, update += 4) {
                const std::uint16_t where = read16(update);
                if (where < words) voice[where] = read16(update + 2);
            }
            mix_voice(voice, ms * kPerMs);
        }
        std::array<std::uint8_t, kVoiceWords * 2> bytes;
        for (std::size_t i = 0; i < words; ++i) {
            bytes[i * 2] = static_cast<std::uint8_t>(voice[i] >> 8);
            bytes[i * 2 + 1] = static_cast<std::uint8_t>(voice[i]);
        }
        write(address, std::span(bytes).first(words * 2));
        address = pair(&voice[kNext]);
    }
}

void AxMicrocode::mix_voice(Voice& voice, std::size_t first) {
    if (voice[kRunning] != 1) return;
    std::array<std::int16_t, kPerMs> samples;
    SampleReader reader(aram_, voice.data(), first_version_ ? kFirstLoopCounter : kLoopCounter);
    std::array<std::int16_t, 4> last;
    if (voice[kResampler] >= 2) {  // at the voice's own rate
        for (auto& sample : samples) sample = reader.next();
        std::copy_n(samples.end() - 4, 4, last.begin());
    } else {
        for (std::size_t i = 0; i < 4; ++i) last[i] = s16(voice[kLastSamples + i]);
        // More than 4 samples of input per output is out of the hardware's range.
        const std::uint32_t ratio = std::min(pair(&voice[kRatio]), 0x40000u);
        std::uint32_t position = voice[kFraction];
        for (auto& sample : samples) {
            for (position += ratio; position >= 0x10000; position -= 0x10000) last = {last[1], last[2], last[3], reader.next()};
            sample = voice[kResampler] == 0
                         ? cubic(last, position)
                         : static_cast<std::int16_t>((last[0] * std::int64_t{0x10000 - position} + last[1] * std::int64_t{position}) >> 16);
        }
        voice[kFraction] = static_cast<std::uint16_t>(position);
    }
    for (std::size_t i = 0; i < 4; ++i) voice[kLastSamples + i] = u16(last[i]);
    reader.save();

    for (auto& sample : samples) {
        sample = clamp16(std::int64_t{sample} * s16(voice[kEnvelope]) >> 15);
        voice[kEnvelope] = static_cast<std::uint16_t>(voice[kEnvelope] + voice[kEnvelope + 1]);
    }
    if (!first_version_ && voice[kLowPass]) {
        for (auto& sample : samples) {
            sample = clamp16((std::int64_t{voice[kLowPass + 2]} * sample + std::int64_t{s16(voice[kLowPass + 3])} * s16(voice[kLowPass + 1])) >> 15);
            voice[kLowPass + 1] = u16(sample);
        }
    }

    const Routing route = routing(voice[kMixerControl]);
    for (std::size_t b = 0; b < route.size(); ++b) {
        if (!route[b].on) continue;
        std::int32_t* const bus = (b < 3 ? main_ : b < 6 ? aux_a_ : aux_b_)[b % 3].data() + first;
        std::uint16_t volume = voice[kVolume[b]];
        const std::uint16_t slope = route[b].ramp ? voice[kVolume[b] + 1] : std::uint16_t{0};
        std::int16_t mixed = 0;
        for (std::size_t i = 0; i < kPerMs; ++i) {
            mixed = clamp16(std::int64_t{samples[i]} * volume >> 15);
            bus[i] += mixed;
            volume = static_cast<std::uint16_t>(volume + slope);
        }
        voice[kVolume[b]] = volume;
        voice[kLast[b]] = u16(mixed);
    }
}

// Too loud: this frame gets the attack ramp for how far the last release had come, and the next
// ones the release ramps. The table has 11 attack ramps, then the release ones, last first.
void AxMicrocode::compress(std::uint16_t threshold, std::uint16_t release, std::uint32_t table) {
    bool loud = false;
    for (std::size_t i = 0; i < kSamples; ++i)
        loud = loud || std::abs(std::int64_t{main_[0][i]}) > threshold || std::abs(std::int64_t{main_[1][i]}) > threshold;
    std::uint32_t ramp;
    if (loud) {
        ramp = compressor_;
        compressor_ = release;
    } else if (compressor_) {
        ramp = 11 + --compressor_;
    } else {
        return;
    }
    table += ramp * static_cast<std::uint32_t>(kSamples) * 2;
    for (std::uint32_t i = 0; i < kSamples; ++i) {
        const std::int64_t gain = read16(table + i * 2);
        for (std::size_t b = 0; b < 2; ++b) main_[b][i] = static_cast<std::int32_t>(main_[b][i] * gain >> 15);
    }
}

void AxMicrocode::output(std::uint32_t address) {
    std::array<std::uint8_t, kSamples * 4> bytes;
    for (std::size_t i = 0; i < kSamples; ++i) {
        const auto right = u16(clamp16(main_[1][i])), left = u16(clamp16(main_[0][i]));
        bytes[i * 4] = static_cast<std::uint8_t>(right >> 8);
        bytes[i * 4 + 1] = static_cast<std::uint8_t>(right);
        bytes[i * 4 + 2] = static_cast<std::uint8_t>(left >> 8);
        bytes[i * 4 + 3] = static_cast<std::uint8_t>(left);
    }
    write(address, bytes);
}

}  // namespace ezy::gc
