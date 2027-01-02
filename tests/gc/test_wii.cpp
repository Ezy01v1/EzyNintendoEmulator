#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "disc_builder.hpp"
#include "gc/disc.hpp"
#include "gc/gamecube.hpp"
#include "gc/wii/aes.hpp"
#include "ppc_asm.hpp"

using ezy::gc::Disc;
using ezy::gc::GameCube;
using ezy::gc::wii::Aes;
using Bytes = std::vector<std::uint8_t>;

namespace {

void put32(Bytes& b, std::size_t at, std::uint32_t v) {
    for (std::size_t i = 0; i < 4; ++i) b[at + i] = static_cast<std::uint8_t>(v >> (24 - 8 * i));
}
void put(Bytes& b, std::size_t at, std::string_view text) { std::ranges::copy(text, b.begin() + static_cast<std::ptrdiff_t>(at)); }

// The data of a game partition: a header, an apploader that loads one piece of 32 bytes from
// kPiece to 0x80004000, and that piece, the game: it stores a word in MEM2 and loops.
constexpr std::uint32_t kPiece = 0x9000, kDataSize = 0x7C00 * 3;
Bytes game_data() {
    using namespace ppc;
    Bytes d(kDataSize);
    put(d, 0, "RTSE01");
    put32(d, 0x18, 0x5D1C9EA3);
    put32(d, 0x420, 0x2800 >> 2);  // a DOL's header, here only zeros
    put32(d, 0x424, 0x2C00 >> 2);
    put32(d, 0x428, 0x20 >> 2);
    const std::vector<std::uint32_t> loader{
        lis(6, 0x8120), addi(7, 6, 0x20), stw(7, 0, 3), addi(7, 6, 0x24), stw(7, 0, 4), addi(7, 6, 0x60), stw(7, 0, 5), blr(),
        blr(),  // 0x20: init
        // 0x24: what to load, once
        lis(6, 0x8120), lwz(7, 0x100, 6), li(8, 1), stw(8, 0x100, 6), cmpwi(0, 7, 0), li(9, 0x20), stw(9, 0, 4), li(9, kPiece >> 2), stw(9, 0, 5),
        lis(9, 0x8000), ori(9, 9, 0x4000), stw(9, 0, 3), subfic(3, 7, 1), blr(), ori(0, 0, 0),
        lis(3, 0x8000), ori(3, 3, 0x4000), blr()};  // 0x60: where to start
    put32(d, 0x2440 + 0x10, 0x81200000);
    put32(d, 0x2440 + 0x14, 0x200);
    for (std::size_t i = 0; i < loader.size(); ++i) put32(d, 0x2460 + 4 * i, loader[i]);
    const std::vector<std::uint32_t> game{lis(3, 0x9000), li(4, 0x1234), stw(4, 0x1000, 3), b(0)};
    for (std::size_t i = 0; i < game.size(); ++i) put32(d, kPiece + 4 * i, game[i]);
    return d;
}

constexpr std::size_t kPartition = 0x50000, kData = 0x20000;
// What is around the data. `clear`: an image like NKit's.
Bytes disc_with(const Bytes& data, bool clear) {
    Bytes image(kPartition + kData + data.size());
    put(image, 0, "RTSE01");
    put32(image, 0x18, 0x5D1C9EA3);
    image[0x60] = image[0x61] = clear;
    put32(image, 0x40000, 1);
    put32(image, 0x40004, 0x40020 >> 2);
    put32(image, 0x40020, kPartition >> 2);
    const std::size_t p = kPartition;
    put(image, p + 0x1DC, std::string_view("\0\1\0\0RTSE", 8));
    put32(image, p + 0x2A4, 0x208);
    put32(image, p + 0x2A8, 0x2C0 >> 2);
    put32(image, p + 0x2B8, kData >> 2);
    put32(image, p + 0x2BC, static_cast<std::uint32_t>(data.size() >> 2));
    put32(image, p + 0x2C0 + 0x188, 36);  // the IOS it asks for
    put(image, p + 0x2C0 + 0x18C, std::string_view("\0\1\0\0RTSE", 8));
    std::ranges::copy(data, image.begin() + kPartition + kData);
    return image;
}

// AES the plain way, to have something to decrypt.
class Encryptor {
public:
    explicit Encryptor(const Aes::Block& key) {
        for (int i = 0; i < 256; ++i) {
            // The inverse in the field, by trying.
            int inverse = 0;
            for (int j = 1; i && j < 256; ++j)
                if (times(static_cast<std::uint8_t>(i), static_cast<std::uint8_t>(j)) == 1) inverse = j;
            int s = 0x63;
            for (int r = 0; r < 5; ++r) s ^= (inverse << r | inverse >> (8 - r)) & 0xFF;
            box_[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(s);
        }
        std::copy(key.begin(), key.end(), words_.begin());
        std::uint8_t round = 1;
        for (std::size_t i = 16; i < words_.size(); i += 4) {
            std::array<std::uint8_t, 4> w;
            std::copy_n(words_.begin() + static_cast<std::ptrdiff_t>(i) - 4, 4, w.begin());
            if (i % 16 == 0) {
                w = {static_cast<std::uint8_t>(box_[w[1]] ^ round), box_[w[2]], box_[w[3]], box_[w[0]]};
                round = times(round, 2);
            }
            for (std::size_t b = 0; b < 4; ++b) words_[i + b] = words_[i + b - 16] ^ w[b];
        }
    }
    void encrypt(Aes::Block iv, std::span<std::uint8_t> data) const {
        for (std::size_t at = 0; at < data.size(); at += 16) {
            Aes::Block s;
            for (std::size_t i = 0; i < 16; ++i) s[i] = data[at + i] ^ iv[i] ^ words_[i];
            for (std::size_t r = 1; r <= 10; ++r) {
                Aes::Block t;
                for (std::size_t i = 0; i < 16; ++i) t[i] = box_[s[(i + 4 * (i % 4)) % 16]];
                for (std::size_t c = 0; c < 16; c += 4)
                    for (std::size_t b = 0; b < 4; ++b)
                        s[c + b] = r == 10 ? t[c + b] : static_cast<std::uint8_t>(times(t[c + b], 2) ^ times(t[c + (b + 1) % 4], 3) ^ t[c + (b + 2) % 4] ^ t[c + (b + 3) % 4]);
                for (std::size_t i = 0; i < 16; ++i) s[i] ^= words_[16 * r + i];
            }
            std::ranges::copy(s, data.begin() + static_cast<std::ptrdiff_t>(at));
            iv = s;
        }
    }

private:
    static std::uint8_t times(std::uint8_t a, std::uint8_t b) {
        int out = 0, x = a;
        for (int n = b; n; n >>= 1, x = (x << 1) ^ (x & 0x80 ? 0x11B : 0))
            if (n & 1) out ^= x;
        return static_cast<std::uint8_t>(out);
    }
    std::array<std::uint8_t, 256> box_{};
    std::array<std::uint8_t, 176> words_{};
};

// One request to IOS, as the game would make it. The result, once it is answered.
std::int32_t ask(GameCube& gc, std::uint32_t command, std::uint32_t descriptor, std::initializer_list<std::uint32_t> arguments) {
    auto& memory = gc.memory();
    constexpr std::uint32_t kAt = 0x10002000, kMessage = 0x0D000000, kControl = 0x0D000004;
    memory.write32(kAt, command);
    memory.write32(kAt + 8, descriptor);
    std::uint32_t at = kAt + 0xC;
    for (const auto a : arguments) memory.write32(at, a), at += 4;
    memory.write32(kMessage, kAt);
    memory.write32(kControl, 1);
    for (int i = 0; i < 10 && !(memory.read32(kControl) & 4); ++i) {
        gc.run_field();
        if (memory.read32(kControl) & 2) memory.write32(kControl, 2);  // taken
    }
    CHECK(memory.read32(0x0D000008) == kAt);
    CHECK(memory.read32(kAt) == 8);
    CHECK(memory.read32(kAt + 8) == command);
    memory.write32(kControl, 4);
    return static_cast<std::int32_t>(memory.read32(kAt + 4));
}
void put_text(GameCube& gc, std::uint32_t at, std::string_view text) {
    for (std::uint32_t i = 0; i <= text.size(); ++i) gc.memory().write8(at + i, i < text.size() ? static_cast<std::uint8_t>(text[i]) : std::uint8_t{0});
}

struct Folder {
    std::filesystem::path path;
    explicit Folder(std::string_view name) : path(std::filesystem::temp_directory_path() / name) {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~Folder() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}  // namespace

TEST_CASE("AES-128: the example of FIPS 197, and what the test's own encryption makes") {
    Aes::Block key{}, block{0x69, 0xC4, 0xE0, 0xD8, 0x6A, 0x7B, 0x04, 0x30, 0xD8, 0xCD, 0xB7, 0x80, 0x70, 0xB4, 0xC5, 0x5A};
    for (std::size_t i = 0; i < 16; ++i) key[i] = static_cast<std::uint8_t>(i);
    Aes(key).decrypt({}, block);
    for (std::size_t i = 0; i < 16; ++i) CHECK(block[i] == i * 0x11);
    Bytes data(64);
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>(i * 7);
    const Bytes plain = data;
    Encryptor(key).encrypt(block, data);
    CHECK(data != plain);
    Aes(key).decrypt(block, data);
    CHECK(data == plain);
}

TEST_CASE("A Wii disc in the clear is read from its game partition") {
    TempImage image("wii_clear", disc_with(game_data(), true));
    const auto disc = Disc::open(image);
    REQUIRE(disc);
    CHECK(disc->wii());
    CHECK(disc->game_id() == "RTSE01");
    CHECK(disc->partition() == kPartition);
    CHECK(disc->fst_offset() == 0x2C00);
    CHECK(disc->tmd().size() == 0x208);
    std::array<std::uint8_t, 4> raw{};
    CHECK(disc->read_raw(0x40000, raw));
    CHECK(raw[3] == 1);
    CHECK(disc->read(0x18, raw));
    CHECK(raw[0] == 0x5D);
}

TEST_CASE("An encrypted disc in a WBFS file needs the user's key") {
    const Aes::Block common{9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 11, 12, 13, 14, 15, 16}, title{1, 2, 3, 4, 5};
    const Bytes plain = game_data();
    Bytes data(plain.size() / 0x7C00 * 0x8000);
    const Encryptor with_title(title);
    for (std::size_t n = 0; n < plain.size() / 0x7C00; ++n) {
        const auto cluster = std::span(data).subspan(n * 0x8000, 0x8000);
        Aes::Block iv{};
        for (std::size_t i = 0; i < 16; ++i) cluster[0x3D0 + i] = iv[i] = static_cast<std::uint8_t>(n + i);
        std::copy_n(plain.begin() + static_cast<std::ptrdiff_t>(n * 0x7C00), 0x7C00, cluster.begin() + 0x400);
        with_title.encrypt(iv, cluster.subspan(0x400));
    }
    Bytes disc_image = disc_with(data, false);
    Aes::Block key = title, iv{0, 1, 0, 0, 'R', 'T', 'S', 'E'};
    Encryptor(common).encrypt(iv, key);
    std::ranges::copy(key, disc_image.begin() + kPartition + 0x1BF);

    // Blocks of 64 KiB, the second and third of the disc the other way round.
    constexpr std::size_t kBlock = 0x10000;
    disc_image.resize((disc_image.size() + kBlock - 1) / kBlock * kBlock);
    const std::size_t count = disc_image.size() / kBlock;
    Bytes file((count + 9) * kBlock);
    put(file, 0, "WBFS");
    file[8] = 9;
    file[9] = 16;
    file[12] = 1;
    for (std::size_t i = 0; i < count; ++i) {
        const auto block = std::span(disc_image).subspan(i * kBlock, kBlock);
        if (std::ranges::all_of(block, [](std::uint8_t b) { return b == 0; })) continue;  // left out
        const std::size_t to = 8 + (i ^ 1);
        file[0x200 + 0x100 + 2 * i + 1] = static_cast<std::uint8_t>(to);
        std::ranges::copy(block, file.begin() + static_cast<std::ptrdiff_t>(to * kBlock));
    }
    Folder folder("ezy_wii_wbfs");
    const auto path = folder.path / "game.wbfs";
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
    auto lock = Disc::Lock::None;
    CHECK_FALSE(Disc::open(path, &lock));
    CHECK(lock == Disc::Lock::NoKey);
    std::ofstream(folder.path / "common-key.bin", std::ios::binary) << "00000000000000000000000000000000";
    CHECK_FALSE(Disc::open(path, &lock));
    CHECK(lock == Disc::Lock::WrongKey);
    std::ofstream(folder.path / "common-key.bin", std::ios::binary) << "0908070605040302 01000B0C0D0E0F10\r\n";
    const auto disc = Disc::open(path, &lock);
    REQUIRE(disc);
    CHECK(lock == Disc::Lock::None);
    CHECK(disc->size() >= plain.size());
    Bytes read(plain.size() - 0x7B00);
    REQUIRE(disc->read(0x7B00, read));  // across clusters
    CHECK(std::ranges::equal(read, std::span(plain).subspan(0x7B00)));
}

TEST_CASE("The console's clock says the date it is given") {
    TempImage image("wii_clock", disc_with(game_data(), true));
    const auto gc = GameCube::create(image);
    REQUIRE(gc);
    const std::uint64_t system = gc->memory().read64(0x30D8);
    gc->set_clock(852'000'000);  // in 2026
    const auto time = std::uint64_t{gc->cpu().spr(ezy::gc::spr::kTbu)} << 32 | gc->cpu().spr(ezy::gc::spr::kTbl);
    CHECK(time == 852'000'000ull * 60'750'000);  // what OSGetTime gives
    CHECK(time + gc->memory().read64(0x30D8) < system + 86400ull * 365 * 40 * 60'750'000);  // OSGetSystemTime: not twice
}

TEST_CASE("A Wii game boots through its apploader and talks to IOS") {
    TempImage image("wii_boot", disc_with(game_data(), true));
    Folder folder("ezy_wii_nand");
    for (const bool jit : {false, true}) {
        const auto gc = GameCube::create(image);
        REQUIRE(gc);
        REQUIRE(gc->wii());
        gc->ios()->set_folder(folder.path, true);
        if (jit && !gc->set_cpu_jit(true)) continue;
        gc->set_idle_skip(jit);
        gc->run_field();
        auto& memory = gc->memory();
        CHECK(memory.read32(0x10001000) == 0x1234);
        CHECK(memory.read32(0xF8) == 243'000'000);
        CHECK((memory.read32(0x3140) >> 16) == 36);
        CHECK(gc->cpu().spr(ezy::gc::spr::kPvr) == 0x00087102);
        // 729 MHz while the devices count at 486.
        const auto before = gc->cycles();
        const auto instructions = gc->stats().instructions;
        gc->run_field();
        const auto ticks = static_cast<double>(gc->cycles() - before);
        CHECK(static_cast<double>(gc->stats().instructions - instructions) / ticks == doctest::Approx(1.5).epsilon(0.001));

        if (!jit) continue;  // it would take long
        constexpr std::uint32_t kText = 0x10003000, kBuffer = 0x10004000, kIn = 0x10005000;
        put_text(*gc, kText, "/dev/nothing");
        CHECK(ask(*gc, 1, 0, {kText, 0}) == -6);
        put_text(*gc, kText, "/dev/di");
        const auto di = static_cast<std::uint32_t>(ask(*gc, 1, 0, {kText, 0}));
        memory.write32(kIn + 4, 0x20);
        memory.write32(kIn + 8, kPiece >> 2);
        CHECK(ask(*gc, 6, di, {0x71, kIn, 0x20, kBuffer, 0x20}) == 1);
        CHECK(memory.read32(kBuffer) == ppc::lis(3, 0x9000));
        // The title's identity.
        put_text(*gc, kText, "/dev/es");
        const auto es = static_cast<std::uint32_t>(ask(*gc, 1, 0, {kText, 0}));
        memory.write32(kIn, kBuffer);
        memory.write32(kIn + 4, 8);
        CHECK(ask(*gc, 7, es, {0x20, 0, 1, kIn}) == 0);
        CHECK(memory.read32(kBuffer) == 0x00010000);
        // Files: made, written, read back, listed and deleted.
        put_text(*gc, kText, "/dev/fs");
        const auto fs = static_cast<std::uint32_t>(ask(*gc, 1, 0, {kText, 0}));
        for (std::uint32_t i = 0; i < 0x4C; ++i) memory.write8(kIn + i, 0);
        put_text(*gc, kIn + 6, "/tmp/save.bin");
        CHECK(ask(*gc, 6, fs, {9, kIn, 0x4C, 0, 0}) == 0);
        CHECK(ask(*gc, 6, fs, {9, kIn, 0x4C, 0, 0}) == -105);
        put_text(*gc, kText, "/tmp/save.bin");
        const auto file = static_cast<std::uint32_t>(ask(*gc, 1, 0, {kText, 3}));
        CHECK(ask(*gc, 4, file, {0x10001000, 4}) == 4);
        CHECK(ask(*gc, 5, file, {0, 0}) == 0);
        CHECK(ask(*gc, 3, file, {kBuffer, 16}) == 4);
        CHECK(memory.read32(kBuffer) == 0x1234);
        CHECK(ask(*gc, 2, file, {}) == 0);
        CHECK(ask(*gc, 6, fs, {7, kText, 64, 0, 0}) == 0);
        CHECK(ask(*gc, 1, 0, {kText, 1}) == -106);
        // No way out of the folder.
        put_text(*gc, kText, "/tmp/../../secret");
        CHECK(ask(*gc, 1, 0, {kText, 1}) == -106);
    }
    // The settings say that the screen is wide.
    std::ifstream settings(folder.path / "shared2/sys/SYSCONF", std::ios::binary);
    std::string bytes(std::istreambuf_iterator<char>(settings), {});
    CHECK(bytes.size() == 0x4000);
    CHECK(bytes.ends_with("SCed"));
    const auto at = bytes.find("IPL.AR");
    REQUIRE(at != std::string::npos);
    CHECK(bytes[at + 6] == 1);
}
