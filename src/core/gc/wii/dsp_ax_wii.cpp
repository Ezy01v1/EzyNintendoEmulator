#include "gc/wii/dsp_ax_wii.hpp"

#include <algorithm>
#include <cstdlib>

#include "gc/dsp_ax_voice.hpp"
#include "gc/gekko/gekko.hpp"
#include "gc/gekko/gekko_ops.hpp"
#include "gc/memory.hpp"

namespace ezy::gc::wii {

namespace {

using namespace ax;

constexpr std::uint32_t kInit = 0xDCD10000, kResumed = 0xDCD10001, kYield = 0xDCD10002, kSync = 0xDCD10004;
constexpr std::uint32_t kListPrefix = 0xBABE0000;
constexpr std::uint32_t kBusBytes = AxWiiMicrocode::kSamples * 4;
constexpr std::uint16_t kFull = 0x8000;

// Word offsets in a voice's parameter block. Only the old versions have the updates, before the envelope.
constexpr std::size_t kNext = 0, kResampler = 4, kMixerControl = 6, kRunning = 8, kStream = 9, kMixer = 10, kLastMixed = 41,
                      kUpdateCounts = 53, kUpdates = 56, kEnvelope = 53, kUpdateWords = 5;
// From the envelope on.
constexpr std::size_t kSound = 2, kLowPass = 40, kBiquad = 44, kBiquadWords = 10;

// The twelve volumes, each with its slope: which bus, and which of left, right and surround.
struct Into {
    std::uint8_t bus, side;
    std::uint8_t on, ramp;  // bits of the mixer control
    std::uint8_t last;      // where the last sample goes
};
constexpr std::array<Into, 12> kInto{{{0, 0, 0, 2, 0}, {0, 1, 1, 2, 4}, {1, 0, 16, 18, 1}, {1, 1, 17, 18, 5},
                                      {2, 0, 21, 23, 2}, {2, 1, 22, 23, 6}, {3, 0, 26, 28, 3}, {3, 1, 27, 28, 7},
                                      {0, 2, 3, 4, 8}, {1, 2, 19, 20, 9}, {2, 2, 24, 25, 10}, {3, 2, 29, 30, 11}}};

}  // namespace

bool AxWiiMicrocode::known(std::uint32_t crc) {
    static constexpr std::array<std::uint32_t, 8> kVersions{0x2EA36CE6, 0x5EF56DA3, 0x347112BA, 0xFA450138,
                                                            0xADBC06BD, 0x4CC52064, 0xD9C4BF34, 0x7699AF32};
    return std::ranges::find(kVersions, crc) != kVersions.end();
}

void AxWiiMicrocode::start(std::uint32_t crc) {
    crc_ = crc;
    old_ = crc == 0xFA450138 || crc == 0x7699AF32;
    filters_ = crc == 0x347112BA || crc == 0x4CC52064;
    state_ = State::ListSize;
    buses_ = {};
    aux_volume_.fill(kFull);
    main_volume_ = kFull;
    compressor_ = 0;
    send_(kInit, 0);
}

void AxWiiMicrocode::receive(std::uint32_t mail) {
    switch (state_) {
        case State::ListSize:
            if ((mail & 0xFFFF0000) != kListPrefix) return;
            list_words_ = mail & 0xFFFF;
            state_ = State::ListAddress;
            return;
        case State::ListAddress:
            run_list(mail, list_words_);
            state_ = State::NextTask;
            send_(kYield, kListCycles);
            return;
        case State::NextTask:
            switch (mail & 0xFFFF) {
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

std::uint16_t AxWiiMicrocode::read16(std::uint32_t address) const {
    address &= 0x3FFFFFFF;
    if (!is_ram(address, 2, memory_.size())) return 0;
    return static_cast<std::uint16_t>(memory_[address] << 8 | memory_[address + 1]);
}

std::uint32_t AxWiiMicrocode::read32(std::uint32_t address) const { return std::uint32_t{read16(address)} << 16 | read16(address + 2); }

void AxWiiMicrocode::write(std::uint32_t address, std::span<const std::uint8_t> bytes) {
    address &= 0x3FFFFFFF;
    if (bytes.empty() || !is_ram(address, static_cast<std::uint32_t>(bytes.size()), memory_.size())) return;
    writes_.note(address, bytes.size());
    std::ranges::copy(bytes, memory_.begin() + address);
}

void AxWiiMicrocode::upload(std::uint32_t address, const Bus& bus) {
    std::array<std::uint8_t, kBusBytes> bytes;
    for (std::size_t i = 0; i < kSamples; ++i)
        for (std::size_t b = 0; b < 4; ++b) bytes[i * 4 + b] = static_cast<std::uint8_t>(static_cast<std::uint32_t>(bus[i]) >> (24 - 8 * b));
    write(address, bytes);
}

AxWiiMicrocode::Bus AxWiiMicrocode::download(std::uint32_t address) const {
    Bus bus;
    for (std::uint32_t i = 0; i < kSamples; ++i) bus[i] = static_cast<std::int32_t>(read32(address + i * 4));
    return bus;
}

std::array<std::uint16_t, AxWiiMicrocode::kSamples> AxWiiMicrocode::ramp(std::uint16_t& last, std::uint16_t volume) {
    std::array<std::uint16_t, kSamples> out;
    const int from = last, way = volume - from;
    for (std::size_t i = 0; i < kSamples; ++i) out[i] = static_cast<std::uint16_t>(from + way * static_cast<int>(i + 1) / static_cast<int>(kSamples));
    last = volume;
    return out;
}

void AxWiiMicrocode::run_list(std::uint32_t address, std::uint32_t words) {
    std::vector<std::uint16_t> list(words);
    for (std::uint32_t i = 0; i < words; ++i) list[i] = read16(address + i * 2);
    std::size_t at = 0;
    const auto word = [&]() -> std::uint16_t { return at < list.size() ? list[at++] : std::uint16_t{0}; };
    const auto pointer = [&] {
        const std::uint32_t high = word();
        return high << 16 | word();
    };
    auto& main = buses_[0];
    const auto mix = [](Bus& bus, const Bus& more, const std::array<std::uint16_t, kSamples>& volume) {
        for (std::size_t i = 0; i < kSamples; ++i) bus[i] += static_cast<std::int32_t>(std::int64_t{more[i]} * volume[i] >> 15);
    };
    enum class Do : std::uint8_t { SetUp, AddBoth, SubAdd, AddSub, Voices, SetVoices, MixSet, MixA, MixB, MixC, UploadA, UploadB, Compress, Output, OutputMore, Remotes, End };
    static constexpr std::array<Do, 15> kNew{Do::SetUp, Do::AddBoth, Do::SubAdd, Do::AddSub, Do::Voices, Do::MixA, Do::MixB, Do::MixC,
                                             Do::UploadA, Do::UploadB, Do::Compress, Do::Output, Do::OutputMore, Do::Remotes, Do::End};
    static constexpr std::array<Do, 16> kOld{Do::SetUp, Do::AddBoth, Do::SubAdd, Do::AddSub, Do::SetVoices, Do::MixSet, Do::MixA, Do::MixB, Do::MixC,
                                             Do::UploadA, Do::UploadB, Do::Compress, Do::Output, Do::OutputMore, Do::Remotes, Do::End};
    const std::span<const Do> commands = old_ ? std::span<const Do>(kOld) : std::span<const Do>(kNew);
    std::uint32_t voices = 0;
    while (at < list.size()) {
        const auto number = word();
        if (number >= commands.size()) continue;
        switch (const auto command = commands[number]) {
            case Do::SetUp: set_up(pointer()); break;
            case Do::AddBoth:
            case Do::SubAdd: {
                const auto in = download(pointer());
                for (std::size_t i = 0; i < kSamples; ++i) {
                    main[0][i] += command == Do::AddBoth ? in[i] : -in[i];
                    main[1][i] += in[i];
                }
                break;
            }
            case Do::AddSub: {
                const auto from = pointer();
                const auto left = download(from), right = download(from + kBusBytes);
                for (std::size_t i = 0; i < kSamples; ++i) {
                    main[0][i] += left[i];
                    main[1][i] -= right[i];
                }
                break;
            }
            case Do::Voices: mix_voices(pointer()); break;
            case Do::SetVoices: voices = pointer(); break;
            case Do::MixSet: mix_voices(voices); break;
            case Do::MixA:
            case Do::MixB:
            case Do::MixC: {  // a bus to the CPU, and its effects of the last list back into main
                const auto which = static_cast<std::size_t>(command) - static_cast<std::size_t>(Do::MixA);
                const auto volume = ramp(aux_volume_[which], word());
                const auto to = pointer(), from = pointer();
                for (std::uint32_t b = 0; b < 3; ++b) {
                    if (to) upload(to + b * kBusBytes, buses_[which + 1][b]);
                    if (from) mix(main[b], download(from + b * kBusBytes), volume);
                }
                break;
            }
            case Do::UploadA:
            case Do::UploadB: {
                const auto which = static_cast<std::size_t>(command) - static_cast<std::size_t>(Do::UploadA);
                const auto volume = ramp(aux_volume_[which], word());
                const auto to = pointer(), to_c = pointer();
                for (std::uint32_t b = 0; b < 3; ++b) upload(to + b * kBusBytes, buses_[which + 1][b]);
                upload(to_c, buses_[3][which + 1]);
                for (Bus* const bus : {&main[0], &main[1], &main[2], &buses_[3][0]}) mix(*bus, download(pointer()), volume);
                break;
            }
            case Do::Compress: {
                const auto threshold = word(), release = word();
                compress(threshold, release, pointer());
                break;
            }
            case Do::Output:
            case Do::OutputMore: {
                const auto volume = old_ || crc_ == 0xD9C4BF34 ? kFull : word();
                const auto surround = pointer(), to = pointer();
                upload(surround, main[2]);
                if (command == Do::OutputMore) upload(surround + kBusBytes, buses_[3][0]);
                output(to, volume);
                send_(kSync, 0);
                break;
            }
            case Do::Remotes:
                for (int i = 0; i < 4; ++i) write(pointer(), std::array<std::uint8_t, kRemoteSamples * 2>{});
                break;
            case Do::End: return;
        }
    }
}

void AxWiiMicrocode::set_up(std::uint32_t address) {
    for (auto& buses : buses_) {
        for (auto& bus : buses) {
            const auto value = static_cast<std::int32_t>(read32(address));
            const std::int32_t slope = s16(read16(address + 4));
            address += 6;
            for (std::size_t i = 0; i < kSamples; ++i) bus[i] = value ? value + static_cast<std::int32_t>(i) * slope : 0;
        }
    }
}

void AxWiiMicrocode::mix_voices(std::uint32_t address) {
    constexpr int kMostVoices = 1024;
    const std::size_t words = (old_ ? kUpdateWords : 0) + kEnvelope + (filters_ ? kBiquad + kBiquadWords : kBiquad);
    for (int n = 0; address && n < kMostVoices; ++n) {
        Voice voice{};
        for (std::uint32_t i = 0; i < words; ++i) voice[i] = read16(address + i * 2);
        if (old_) {
            std::uint32_t update = pair(&voice[kUpdates]);
            for (std::size_t ms = 0; ms < kSamples / kPerMs; ++ms) {
                for (std::uint32_t left = std::min<std::uint32_t>(voice[kUpdateCounts + ms], 32); left; --left, update += 4) {
                    const std::uint16_t where = read16(update);
                    if (where < words) voice[where] = read16(update + 2);
                }
                mix_voice(voice, ms * kPerMs, kPerMs);
            }
        } else {
            mix_voice(voice, 0, kSamples);
        }
        std::array<std::uint8_t, kMostWords * 2> bytes;
        for (std::size_t i = 0; i < words; ++i) {
            bytes[i * 2] = static_cast<std::uint8_t>(voice[i] >> 8);
            bytes[i * 2 + 1] = static_cast<std::uint8_t>(voice[i]);
        }
        write(address, std::span(bytes).first(words * 2));
        address = pair(&voice[kNext]);
    }
}

void AxWiiMicrocode::mix_voice(Voice& voice, std::size_t first, std::size_t count) {
    if (voice[kRunning] != 1) return;
    std::uint16_t* const late = &voice[kEnvelope + (old_ ? kUpdateWords : 0)];
    std::array<std::int16_t, kSamples> buffer;
    const auto samples = std::span(buffer).first(count);
    play({memory_, late + kSound, voice[kRunning], voice[kStream], nullptr}, voice[kResampler], samples);

    for (auto& sample : samples) {
        sample = clamp16(std::int64_t{sample} * late[0] >> 15);
        late[0] = static_cast<std::uint16_t>(late[0] + late[1]);
    }
    if (std::uint16_t* const f = late + kLowPass; f[0]) {
        for (auto& sample : samples) {
            sample = clamp16((std::int64_t{f[2]} * sample + std::int64_t{s16(f[3])} * s16(f[1])) >> 15);
            f[1] = u16(sample);
        }
    }
    if (std::uint16_t* const f = late + kBiquad; filters_ && f[0]) {  // on, x1, x2, y1, y2, b0, b1, b2, a1, a2
        for (auto& sample : samples) {
            const auto part = [&](std::size_t by, int value) { return std::int64_t{s16(f[by])} * value; };
            std::int64_t sum = part(5, sample) + part(6, s16(f[1])) + part(7, s16(f[2])) + part(8, s16(f[3])) + part(9, s16(f[4]));
            sum <<= 2;
            sum += sum & 0x10000 ? 0x8000 : 0x7FFF;
            f[2] = f[1];
            f[1] = u16(sample);
            f[4] = f[3];
            sample = clamp16(sum >> 16);
            f[3] = u16(sample);
        }
    }

    const std::uint32_t control = pair(&voice[kMixerControl]);
    for (std::size_t i = 0; i < kInto.size(); ++i) {
        const auto& into = kInto[i];
        const bool slides = (control >> into.ramp & 1) != 0;
        if (!slides && !(control >> into.on & 1)) continue;
        std::int32_t* const bus = buses_[into.bus][into.side].data() + first;
        std::uint16_t& volume = voice[kMixer + 2 * i];
        const std::uint16_t slope = slides ? voice[kMixer + 2 * i + 1] : std::uint16_t{0};
        std::int16_t mixed = 0;
        for (std::size_t s = 0; s < count; ++s) {
            mixed = clamp16(std::int64_t{samples[s]} * volume >> 15);
            bus[s] += mixed;
            volume = static_cast<std::uint16_t>(volume + slope);
        }
        voice[kLastMixed + into.last] = u16(mixed);
    }
}

// As AxMicrocode's.
void AxWiiMicrocode::compress(std::uint16_t threshold, std::uint16_t release, std::uint32_t table) {
    auto& main = buses_[0];
    bool loud = false;
    for (std::size_t i = 0; i < kSamples; ++i)
        loud = loud || std::abs(std::int64_t{main[0][i]}) > threshold || std::abs(std::int64_t{main[1][i]}) > threshold;
    std::uint32_t step;
    if (loud) {
        step = compressor_;
        compressor_ = release;
    } else if (compressor_) {
        step = 11 + --compressor_;
    } else {
        return;
    }
    table += step * static_cast<std::uint32_t>(kSamples) * 2;
    for (std::uint32_t i = 0; i < kSamples; ++i) {
        const std::int64_t gain = read16(table + i * 2);
        for (std::size_t b = 0; b < 2; ++b) main[b][i] = static_cast<std::int32_t>(main[b][i] * gain >> 15);
    }
}

void AxWiiMicrocode::output(std::uint32_t address, std::uint16_t volume) {
    const auto volumes = ramp(main_volume_, volume);
    std::array<std::uint8_t, kSamples * 4> bytes;
    for (std::size_t i = 0; i < kSamples; ++i) {
        const auto right = u16(clamp16(std::int64_t{buses_[0][1][i]} * volumes[i] >> 15)), left = u16(clamp16(std::int64_t{buses_[0][0][i]} * volumes[i] >> 15));
        bytes[i * 4] = static_cast<std::uint8_t>(right >> 8);
        bytes[i * 4 + 1] = static_cast<std::uint8_t>(right);
        bytes[i * 4 + 2] = static_cast<std::uint8_t>(left >> 8);
        bytes[i * 4 + 3] = static_cast<std::uint8_t>(left);
    }
    write(address, bytes);
}

}  // namespace ezy::gc::wii
