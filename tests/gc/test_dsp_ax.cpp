#include <doctest/doctest.h>

#include <cstdint>
#include <initializer_list>
#include <utility>
#include <vector>

#include "gc/dsp_ax.hpp"

using namespace ezy::gc;

namespace {
constexpr std::uint32_t kList = 0x1000, kVoice = 0x2000, kOut = 0x3000, kSurround = 0x4000, kInit = 0x5000, kAux = 0x6000,
                        kBack = 0x8000, kUpdates = 0xA000, kTable = 0xB000;
constexpr std::uint32_t kNewVersion = 0x07F88145, kFirstVersion = 0x4E8A8B21;

struct AxRig {
    std::vector<std::uint8_t> ram = std::vector<std::uint8_t>(0x20000), aram = std::vector<std::uint8_t>(0x1000);
    std::vector<std::pair<std::uint32_t, std::uint64_t>> mails;
    int resets = 0;
    AxMicrocode ax{ram, aram, [this](std::uint32_t mail, std::uint64_t cycles) { mails.emplace_back(mail, cycles); },
                   [this] { ++resets; }};

    explicit AxRig(std::uint32_t version = kNewVersion) { ax.start(version); }

    void put16(std::uint32_t at, int value) {
        ram[at] = static_cast<std::uint8_t>(value >> 8);
        ram[at + 1] = static_cast<std::uint8_t>(value);
    }
    void put32(std::uint32_t at, std::int32_t value) {
        put16(at, value >> 16);
        put16(at + 2, value);
    }
    [[nodiscard]] int get16(std::uint32_t at) const {
        return static_cast<std::int16_t>(static_cast<std::uint16_t>(ram[at] << 8 | ram[at + 1]));
    }
    [[nodiscard]] std::int32_t get32(std::uint32_t at) const {
        return static_cast<std::int32_t>(static_cast<std::uint32_t>(get16(at)) << 16 | static_cast<std::uint16_t>(get16(at + 2)));
    }
    void voice(int word, int value, std::uint32_t at = kVoice) { put16(at + static_cast<std::uint32_t>(word) * 2, value); }
    [[nodiscard]] int voice(int word) const { return get16(kVoice + static_cast<std::uint32_t>(word) * 2); }

    // A voice that plays 16-bit PCM at its own rate, full volume, to the left and right.
    void pcm16_voice(int samples) {
        voice(4, 2);        // no resampling
        voice(6, 3);        // main left and right
        voice(7, 1);        // running
        voice(9, 0x8000);   // left: 1.0
        voice(11, 0x4000);  // right: 0.5
        voice(50, 0x7FFF);  // envelope
        voice(56, 0x0A);    // PCM16
        voice(60, samples - 1);
        voice(79, 0x0800);  // gain 1.0
    }
    void aram16(std::uint32_t sample, int value) {
        aram[sample * 2] = static_cast<std::uint8_t>(value >> 8);
        aram[sample * 2 + 1] = static_cast<std::uint8_t>(value);
    }
    void run(std::initializer_list<int> words) {
        std::uint32_t at = kList;
        for (const int w : words) {
            put16(at, w);
            at += 2;
        }
        ax.receive(0xBABE0000 | static_cast<std::uint32_t>(words.size()));
        ax.receive(kList);
        ax.receive(0xCDD10003);
    }
    // Empty buses, the voices, the output.
    void play() { run({0, 0, kInit, 2, 0, kVoice, 3, 0x0E, 0, kSurround, 0, kOut, 0x0F}); }
    [[nodiscard]] int right(std::uint32_t i) const { return get16(kOut + i * 4); }
    [[nodiscard]] int left(std::uint32_t i) const { return get16(kOut + i * 4 + 2); }
};
}  // namespace

TEST_CASE("AX answers its mails") {
    AxRig rig;
    REQUIRE(rig.mails.size() == 1);
    CHECK(rig.mails[0] == std::pair{0xDCD10000u, std::uint64_t{0}});
    rig.ax.receive(0xBABE0001);
    rig.put16(kList, 0x0F);
    rig.ax.receive(0x80000000 | kList);  // the DSP ignores the top bits
    REQUIRE(rig.mails.size() == 2);
    CHECK(rig.mails[1] == std::pair{0xDCD10002u, AxMicrocode::kListCycles});
    rig.ax.receive(0xCDD10000);
    REQUIRE(rig.mails.size() == 3);
    CHECK(rig.mails[2] == std::pair{0xDCD10001u, std::uint64_t{0}});
    rig.run({0x0F});
    CHECK(rig.mails.size() == 4);
    CHECK(rig.resets == 0);
    rig.ax.receive(0xBABE0000);
    rig.ax.receive(kList);
    rig.ax.receive(0xCDD10002);
    CHECK(rig.resets == 1);
}

TEST_CASE("AX plays a PCM voice until its end") {
    AxRig rig;
    rig.pcm16_voice(200);
    for (std::uint32_t i = 0; i < 200; ++i) rig.aram16(i, static_cast<int>(i) * 100 - 8000);
    rig.play();
    for (std::uint32_t i = 0; i < 160; ++i) {
        const int sample = (static_cast<int>(i) * 100 - 8000) * 0x7FFF >> 15;
        CHECK(rig.left(i) == sample);
        CHECK(rig.right(i) == sample >> 1);
    }
    CHECK(rig.voice(62) == 160);
    CHECK(rig.voice(7) == 1);
    CHECK(rig.voice(41) == rig.left(159));   // the last samples mixed
    CHECK(rig.voice(44) == rig.right(159));
    rig.play();
    CHECK(rig.left(39) != 0);
    CHECK(rig.left(40) == 0);
    CHECK(rig.voice(7) == 0);  // stopped
}

TEST_CASE("AX loops, and counts the loops of a stream") {
    for (const bool stream : {false, true}) {
        CAPTURE(stream);
        AxRig rig;
        rig.pcm16_voice(10);
        rig.voice(55, 1);
        rig.voice(58, 4);  // back to sample 4
        rig.voice(8, stream);
        for (std::uint32_t i = 0; i < 10; ++i) rig.aram16(i, static_cast<int>(i + 1) * 0x100);
        rig.play();
        for (std::uint32_t i = 0; i < 160; ++i) {
            const std::uint32_t at = i < 10 ? i : 4 + (i - 10) % 6;
            CHECK(rig.left(i) == ((static_cast<int>(at + 1) * 0x100) * 0x7FFF >> 15));
        }
        CHECK(rig.voice(7) == 1);
        CHECK(rig.voice(97) == (stream ? 26 : 0));
    }
}

TEST_CASE("AX decodes ADPCM and 8-bit samples") {
    AxRig rig;
    rig.pcm16_voice(0);
    rig.voice(56, 0);
    rig.voice(62, 2);    // after the header of the first frame
    rig.voice(60, 511);
    rig.voice(80, 0x14);  // predictor 1, scale 16
    rig.voice(65, 0x0800);  // its first coefficient: 1.0, so each nibble adds to the last sample
    rig.aram[1] = 0x1F;     // +16, -16
    rig.aram[2] = 0x72;     // +112, +32
    rig.aram[8] = 0x00;     // the second frame's header: predictor 0 (none), scale 1
    rig.aram[9] = 0x38;     // 3, -8
    rig.voice(50, 0x7FFF);
    rig.voice(9, 0xFFFF);  // about 2.0, to see small values
    rig.play();
    const auto out = [&](int decoded) { return static_cast<int>((std::int64_t{decoded} * 0x7FFF >> 15) * 0xFFFF >> 15); };
    const int expected[] = {16, 0, 112, 144};
    for (std::uint32_t i = 0; i < 4; ++i) CHECK(rig.left(i) == out(expected[i]));
    CHECK(rig.left(13) == out(144));
    CHECK(rig.left(14) == out(3));
    CHECK(rig.left(15) == out(-8));

    AxRig pcm8;
    pcm8.pcm16_voice(100);
    pcm8.voice(56, 0x19);
    pcm8.voice(79, 0x0100);
    pcm8.aram[0] = 0x40;
    pcm8.aram[1] = 0xC0;
    pcm8.play();
    CHECK(pcm8.left(0) == (0x4000 * 0x7FFF >> 15));
    CHECK(pcm8.left(1) == (-0x4000 * 0x7FFF >> 15));
}

TEST_CASE("AX resamples with the ratio of the voice") {
    for (const int type : {0, 1}) {
        CAPTURE(type);
        AxRig rig;
        rig.pcm16_voice(1000);
        rig.voice(4, type);
        rig.voice(83, 0);
        rig.voice(84, 0x8000);  // half speed
        for (std::uint32_t i = 0; i < 1000; ++i) rig.aram16(i, static_cast<int>(i) * 64);
        rig.play();
        CHECK(rig.voice(62) == 80);
        // A straight line stays one, at half the slope.
        for (std::uint32_t i = 20; i < 159; ++i) CHECK(std::abs(rig.left(i + 1) - rig.left(i) - 32) <= 1);
    }
}

TEST_CASE("AX applies volume ramps and updates each millisecond") {
    AxRig rig;
    rig.pcm16_voice(1000);
    for (std::uint32_t i = 0; i < 1000; ++i) rig.aram16(i, 0x4000);
    rig.voice(6, 1 | 8);
    rig.voice(9, 0);
    rig.voice(10, 0x40);
    rig.voice(35, 1);  // one update in the second millisecond: volume 0, slope kept
    rig.voice(40, static_cast<int>(kUpdates));
    rig.put16(kUpdates, 9);
    rig.put16(kUpdates + 2, 0);
    rig.play();
    CHECK(rig.left(0) == 0);
    CHECK(rig.left(31) == (0x3FFF * 31 * 0x40 >> 15));
    CHECK(rig.left(32) == 0);
    CHECK(rig.left(159) == (0x3FFF * 127 * 0x40 >> 15));
    CHECK(rig.right(100) == 0);
    CHECK(static_cast<std::uint16_t>(rig.voice(9)) == 128 * 0x40);
}

TEST_CASE("AX exchanges the aux buses and starts the buses from the dropped voices") {
    AxRig rig;
    rig.put32(kInit, 1000);           // main left: 1000, 1003, ...
    rig.put16(kInit + 4, 3);
    rig.put32(kInit + 6 * 3, -500);   // aux A left
    rig.put32(kBack, 70);             // the effects the CPU returns
    rig.put32(kBack + 160 * 4, 7);
    rig.run({0, 0, kInit, 4, 0, kAux, 0, static_cast<int>(kBack), 0x0E, 0, kSurround, 0, kOut, 0x0F});
    CHECK(rig.get32(kAux) == -500);
    CHECK(rig.get32(kAux + 159 * 4) == -500);
    CHECK(rig.left(0) == 1070);
    CHECK(rig.left(1) == 1003);
    CHECK(rig.right(0) == 7);
}

TEST_CASE("AX compresses a loud frame, then releases") {
    AxRig rig;
    rig.put32(kInit, 20000);
    for (std::uint32_t i = 0; i < 160; ++i) {
        rig.put16(kTable + i * 2, 0x4000);              // attack from rest: a half
        rig.put16(kTable + (11 + 1) * 320 + i * 2, 0x2000);  // the first of two release steps: a quarter
    }
    rig.run({0, 0, kInit, 0x12, 10000, 2, 0, static_cast<int>(kTable), 0x0E, 0, kSurround, 0, kOut, 0x0F});
    CHECK(rig.left(80) == 10000);
    rig.put32(kInit, 8000);
    rig.run({0, 0, kInit, 0x12, 10000, 2, 0, static_cast<int>(kTable), 0x0E, 0, kSurround, 0, kOut, 0x0F});
    CHECK(rig.left(80) == 2000);
}

TEST_CASE("the first AX has shorter voices and other mixer bits") {
    AxRig rig(kFirstVersion);
    rig.pcm16_voice(10);
    rig.voice(6, 0);  // main is always on
    rig.voice(55, 1);
    rig.voice(8, 1);
    rig.voice(94, 0x1234);  // past its block
    for (std::uint32_t i = 0; i < 10; ++i) rig.aram16(i, 0x1000);
    rig.play();
    CHECK(rig.left(0) == 0x0FFF);
    CHECK(rig.voice(93) == 16);  // the loop counter
    CHECK(rig.voice(94) == 0x1234);
}

TEST_CASE("AX survives lists and voices that make no sense") {
    AxRig rig;
    rig.pcm16_voice(10);
    rig.voice(0, 0);
    rig.voice(1, static_cast<int>(kVoice));  // linked to itself
    rig.play();
    rig.run({0x0D, 0, kList, 4});            // a list that chains to itself
    rig.run({2, 0x3FFF, 0xFFF0, 3, 6, 0x3FFF, 0xFFF0, 0x7777});
    rig.run({});
    CHECK(rig.mails.size() == 5);
}
