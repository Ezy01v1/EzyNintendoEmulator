#include <doctest/doctest.h>

#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <iterator>
#include <random>
#include <vector>

#include "gc/dsp_zelda.hpp"
#include "gc/dsp_zelda_mixer.hpp"

using namespace ezy::gc;

namespace {
constexpr std::uint32_t kVoices = 0x1000, kTables = 0x8000, kAfc = 0x9000, kReverbs = 0x9100, kLeft = 0xA000,
                        kRight = 0xC000, kRing = 0xE000, kStream = 0x10000;
constexpr int kLeftBus = 0x0D00, kRightBus = 0x0D60, kLeftReverbBus = 0x0E80;
constexpr std::uint32_t kFrame = ZeldaMixer::kSamples;

struct Ram {
    std::vector<std::uint8_t> ram = std::vector<std::uint8_t>(0x20000), aram = std::vector<std::uint8_t>(0x10000);

    // Tables that interpolate linearly, a quarter circle, and AFC predictors: 0 none, 1 the
    // last sample, 2 the line through the last two.
    Ram() {
        for (int i = 0; i < 64; ++i) {
            put16(kTables + static_cast<std::uint32_t>(i) * 8, i ? 0x8000 - i * 512 : 0x7FFF);
            put16(kTables + static_cast<std::uint32_t>(i) * 8 + 2, i * 512);
        }
        for (int i = 0; i < 128; ++i) put16(kTables + 0x400 + static_cast<std::uint32_t>(i) * 2, i == 0 ? 0x7FFF : i == 127 ? 0 : 0x5A82);
        put16(kAfc + 4, 2048);
        put16(kAfc + 8, 4096);
        put16(kAfc + 10, -2048);
    }
    void put16(std::uint32_t at, int value) {
        ram[at] = static_cast<std::uint8_t>(value >> 8);
        ram[at + 1] = static_cast<std::uint8_t>(value);
    }
    [[nodiscard]] int get16(std::uint32_t at) const {
        return static_cast<std::int16_t>(static_cast<std::uint16_t>(ram[at] << 8 | ram[at + 1]));
    }
    void aram16(std::uint32_t at, int value) {
        aram[at] = static_cast<std::uint8_t>(value >> 8);
        aram[at + 1] = static_cast<std::uint8_t>(value);
    }
    void voice(int word, int value, std::uint32_t index = 0) {
        put16(kVoices + index * 0x180 + static_cast<std::uint32_t>(word) * 2, value);
    }
    [[nodiscard]] int voice(int word) const { return get16(kVoices + static_cast<std::uint32_t>(word) * 2); }
    void channel(int i, int bus, int target, int current) {
        voice(8 + i * 4, bus);
        voice(9 + i * 4, target);
        voice(10 + i * 4, current);
    }
    // A voice from ARAM at `base`, as fast as the output, a quarter as loud, to the left: with
    // the output's volume of 4 it comes out as it is.
    void start_voice(int source, int length, int base = 0) {
        voice(0, 1);
        voice(1, 0);
        voice(2, 0x1000);
        voice(4, 1);
        for (int w = 0x34; w < 0x3C; ++w) voice(w, 0);
        voice(0x30, 0);
        for (int w = 0x3C; w < 0x40; ++w) voice(w, 0);
        channel(0, kLeftBus, 0x4000, 0x4000);
        voice(0x80, source);
        voice(0x81, 0);
        voice(0x8B, length);
        voice(0x8D, base);
    }
};

struct Rig : Ram {
    ZeldaMixer mixer{ram, aram};
    explicit Rig(bool loud = true) {
        mixer.start(loud);
        mixer.set_up(kVoices, kTables, kAfc, kReverbs);
    }
    void run(std::uint32_t frames = 1) {
        mixer.set_output(0x4000, 0x80000000 | kLeft, 0x80000000 | kRight);
        for (std::uint32_t f = 0; f < frames; ++f) {
            mixer.begin_frame();
            mixer.add_voice(0);
            mixer.end_frame();
        }
    }
    [[nodiscard]] int left(std::uint32_t i) const { return get16(kLeft + i * 2); }
    [[nodiscard]] int right(std::uint32_t i) const { return get16(kRight + i * 2); }
};

bool near(int a, int b, int by = 8) { return std::abs(a - b) <= by; }
// The interpolator keeps the last 4 samples of the frame before: a voice comes out 4 late.
constexpr std::uint32_t kLate = 4;
}  // namespace

TEST_CASE("the Zelda mixer plays a voice to its end") {
    for (const bool wide : {true, false}) {
        CAPTURE(wide);
        Rig rig;
        for (std::uint32_t i = 0; i < 100; ++i) {
            const int value = static_cast<int>(i) - 50;
            if (wide) rig.aram16(0x40 + i * 2, value * 256);
            else rig.aram[0x40 + i] = static_cast<std::uint8_t>(value);
        }
        rig.start_voice(wide ? 16 : 8, 100, 0x40);
        rig.run();
        CHECK(rig.voice(1) == 0);
        CHECK(rig.voice(4) == 0);  // the reset is done
        rig.run(2);
        rig.voice(1, 0);
        rig.start_voice(wide ? 16 : 8, 100, 0x40);
        rig.run(2);
        for (std::uint32_t i = 0; i < 100; ++i) CHECK(near(rig.left(kLate + i), (static_cast<int>(i) - 50) * 256));
        for (std::uint32_t i = kLate + 100; i < kFrame * 2; ++i) CHECK(rig.left(i) == 0);
        CHECK(rig.right(10) == 0);
        CHECK(rig.voice(1) == 1);
        rig.run();
        CHECK(rig.left(0) == 0);
    }
}

TEST_CASE("AFC samples decode with their predictors") {
    Rig rig;
    // High: 9 bytes, delta 1 << 6, predictor 1 (adds to the last sample).
    rig.aram[0] = 0x61;
    for (std::size_t i = 1; i < 9; ++i) rig.aram[i] = 0x1F;  // +1, -1
    rig.aram[9] = 0x62;  // predictor 2: +1 bends the line
    rig.aram[10] = 0x10;
    rig.start_voice(9, 32);
    rig.run();
    for (std::uint32_t i = 0; i < 16; ++i) CHECK(near(rig.left(kLate + i), i % 2 ? 0 : 64));
    // The last two were 64 and 0: the line goes down 64 a sample, but the first code (+1) flattens it.
    for (std::uint32_t i = 16; i < 32; ++i) CHECK(near(rig.left(kLate + i), 0));
    CHECK(rig.voice(1) == 1);
    // Low: 5 bytes, 2 bits a sample, 4 times the step.
    Rig low;
    low.aram[0] = 0x40;
    for (std::size_t i = 1; i < 5; ++i) low.aram[i] = 0b01'10'11'00;  // 1, -2, -1, 0
    low.start_voice(5, 16);
    low.run();
    constexpr int kSteps[] = {64, -128, -64, 0};
    for (std::uint32_t i = 0; i < 16; ++i) CHECK(near(low.left(kLate + i), kSteps[i % 4]));
    CHECK(low.voice(1) == 1);
}

// The same samples as AFC (without prediction) and as PCM must sound the same, wherever the
// loop starts and ends and however fast they are played.
TEST_CASE("AFC and PCM voices agree on every length, loop and speed") {
    std::mt19937 random(7);
    const auto pick = [&](int from, int to) { return std::uniform_int_distribution(from, to)(random); };
    for (int round = 0; round < 400; ++round) {
        Rig afc, pcm;
        const int length = pick(1, 300), loop = pick(0, length - 1), ratio = pick(0x100, round % 8 ? 0x3000 : 0xFFFF);
        const bool looping = pick(0, 3) != 0;
        CAPTURE(length);
        CAPTURE(loop);
        CAPTURE(ratio);
        CAPTURE(looping);
        for (std::uint32_t i = 0; i < 304; ++i) {
            const int nibble = pick(-8, 7);
            if (i % 16 == 0) afc.aram[i / 16 * 9] = 0xA0;
            auto& byte = afc.aram[i / 16 * 9 + 1 + i % 16 / 2];
            byte = static_cast<std::uint8_t>(byte | (nibble & 15) << (i % 2 ? 0 : 4));
            pcm.aram16(i * 2, nibble * 1024);
        }
        afc.start_voice(9, length);
        pcm.start_voice(16, length);
        for (Rig* rig : {&afc, &pcm}) {
            rig->voice(2, ratio);
            rig->voice(0x81, looping);
            rig->voice(0x89, loop);
        }
        bool same = true;
        for (int frame = 0; frame < 12 && same; ++frame) {
            afc.run();
            pcm.run();
            for (std::uint32_t i = 0; i < kFrame; ++i) same = same && afc.left(i) == pcm.left(i);
            same = same && afc.voice(1) == pcm.voice(1);
        }
        REQUIRE(same);
    }
}

TEST_CASE("the Zelda mixer resamples, and generates waves") {
    Rig rig;
    for (std::uint32_t i = 0; i < 200; ++i) rig.aram16(i * 2, static_cast<int>(i) * 100);
    rig.start_voice(16, 200);
    rig.voice(2, 0x0800);  // half as fast
    rig.run(2);
    for (std::uint32_t i = 16; i < kFrame * 2; ++i) CHECK(near(rig.left(i), static_cast<int>(i) * 50 - 400));
    // A square wave of 32 samples: the position advances half the ratio.
    rig.start_voice(0, 0);
    rig.run();
    for (std::uint32_t i = 0; i < kFrame; ++i) CHECK(near(rig.left(i), i / 16 % 2 ? -0x4000 : 0x4000));
    // A pattern of 64 samples.
    Rig pattern;
    for (std::uint32_t i = 0; i < 64; ++i) pattern.put16(kTables + 0x280 + i * 2, static_cast<int>(i) * 100);
    pattern.mixer.set_up(kVoices, kTables, kAfc, kReverbs);
    pattern.start_voice(4, 0);
    pattern.voice(2, 0x0800);
    pattern.run();
    for (std::uint32_t i = 0; i < kFrame; ++i) CHECK(near(pattern.left(i), static_cast<int>(i % 64) * 100));
}

TEST_CASE("volumes ramp to their targets, and an ended voice fades out") {
    Rig rig;
    rig.start_voice(0, 0);
    rig.voice(2, 0);  // a constant 0x4000
    rig.channel(0, kLeftBus, 0x4000, 0);
    rig.channel(1, kRightBus, 0x2000, 0x2000);
    rig.channel(2, 0x1234, 0x4000, 0x4000);  // no such bus
    rig.run();
    CHECK(rig.left(0) == 0);
    CHECK(near(rig.left(40), 0x2000));
    CHECK(near(rig.right(40), 0x2000));
    CHECK(rig.voice(10) == 0x4000);
    rig.voice(0x85, 1);
    int frames = 0;
    for (; !rig.voice(1) && frames < 50; ++frames) rig.run();
    CHECK(frames == 15);
    CHECK(near(rig.left(79), 0));
}

TEST_CASE("a voice in a position keeps its loudness from the front to the back") {
    for (const bool loud : {true, false}) {
        Rig rig(loud);
        const auto play = [&](int x, int y) {
            rig.start_voice(0, 0);
            rig.voice(2, 0);
            rig.voice(0x28, x << 8 | y);
            rig.voice(0x2A, 0x4000);
            rig.voice(0x2B, 0x4000);
            rig.voice(0x2C, 1);
            rig.run();
        };
        const int full = loud ? 0x4000 : 0x1000;
        play(0x7F, 0x7F);
        CHECK(near(rig.left(20), full));
        CHECK(rig.right(20) == 0);
        play(0, 0x7F);
        CHECK(rig.left(20) == 0);
        CHECK(near(rig.right(20), full));
        play(0x40, 0);  // behind
        CHECK(near(rig.left(20), full * 0x5A82 / 0x8000));
        CHECK(near(rig.right(20), full * 0x5A82 / 0x8000));
    }
}

TEST_CASE("a reverb plays its ring back a turn later") {
    Rig rig;
    const std::uint32_t block = kReverbs + 2 * 32;  // that of the front left
    rig.put16(block, 2);                            // the filter does not touch what is mixed
    rig.put16(block + 2, 3);                        // three frames
    rig.put16(block + 6, static_cast<int>(kRing));
    rig.put16(block + 8, kLeftBus);
    rig.put16(block + 10, 0x4000);
    rig.start_voice(0, 0);
    rig.voice(2, 0);
    rig.channel(0, kLeftReverbBus, 0x4000, 0x4000);
    rig.run();
    CHECK(rig.left(40) == 0);
    CHECK(near(rig.get16(kRing + 40), 0x1000));
    rig.voice(0, 0);
    rig.run(3);
    CHECK(rig.left(40) == 0);
    CHECK(rig.left(kFrame + 40) == 0);
    CHECK(near(rig.left(kFrame * 2 + 40), 0x2000));
    CHECK(rig.left(kFrame * 2 + 4) == 0);  // the 8 samples of before come first
}

TEST_CASE("a stream in main memory goes on at its loop") {
    Rig rig;
    for (std::uint32_t i = 0; i < 100; ++i) {
        rig.put16(kStream + i * 2, 1000);
        rig.put16(kStream + 0x1000 + i * 2, 2000);
    }
    rig.start_voice(33, 0);
    rig.voice(0x3B, 120);  // samples left
    rig.voice(0x8A, 50);   // the loop's start
    rig.voice(0x8C, 1);    // kStream
    rig.voice(0x88, 1);
    rig.voice(0x89, 0x1000);
    rig.run();
    CHECK(near(rig.left(kLate), 1000));
    CHECK(near(rig.left(kLate + 49), 1000));
    CHECK(near(rig.left(kLate + 50), 2000));
    CHECK(rig.voice(0x34) == 30);
    CHECK(rig.voice(0x3B) == 40);
    CHECK(rig.voice(1) == 0);
    rig.run();
    CHECK(rig.voice(1) == 1);
}

TEST_CASE("the microcode mixes the voices whose flags are set, in each protocol") {
    struct Version {
        std::uint32_t crc;
        std::initializer_list<std::uint32_t> before, syncs;
    };
    const Version versions[] = {
        {0x2FCDF1EC, {5, 0x01000020, kVoices, kTables, kAfc, kReverbs, 3, 0x02014000, kLeft, kRight},
         {0, 0x00004000, 0, 0x00010000}},
        {0x56D36052, {5, 0x01000020, kVoices, kTables, kAfc, kReverbs, 3, 0x02014000, kLeft, kRight}, {0, 0x40000000, 0}},
        {0x42F64AC4, {0x81000020, kVoices, kTables, kAfc, kReverbs, 0x82014000, kLeft, kRight}, {0}},
    };
    for (const auto& version : versions) {
        CAPTURE(version.crc);
        Ram memory;
        ZeldaMicrocode microcode(memory.ram, memory.aram, [](std::uint32_t, bool) {}, [] {});
        for (const std::uint32_t index : {0u, 1u}) {
            memory.voice(0, 1, index);
            memory.voice(6, 1, index);  // a constant sample
            memory.voice(0x33, index ? 0x100 : 0x1000, index);
            memory.voice(8, kLeftBus, index);
            memory.voice(9, 0x4000, index);
            memory.voice(10, 0x4000, index);
        }
        microcode.start(version.crc);
        for (const auto mail : version.before) microcode.receive(mail);
        for (const auto mail : version.syncs) microcode.receive(mail);
        // The light protocol has no flags: both sound.
        CHECK(memory.get16(kLeft + 20) == (version.crc == 0x42F64AC4 ? 0x1100 : 0x100));
    }
}

TEST_CASE("the Zelda mixer survives voices and reverbs that make no sense") {
    std::mt19937 random(11);
    constexpr int kSources[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 12, 16, 33, 99};
    for (int round = 0; round < 600; ++round) {
        Rig rig;
        for (std::uint32_t at = kVoices; at < kVoices + 0x180; ++at) rig.ram[at] = static_cast<std::uint8_t>(random());
        for (std::uint32_t at = kReverbs; at < kReverbs + 128; ++at) rig.ram[at] = static_cast<std::uint8_t>(random());
        rig.voice(1, 0);
        rig.voice(6, 0);
        rig.voice(0x80, kSources[static_cast<std::size_t>(round) % std::size(kSources)]);
        if (round % 3 == 0)
            for (const int high : {0x34, 0x3A, 0x88, 0x8A}) rig.voice(high, 0);
        rig.run(4);
    }
}
