// Headless GBA runner.
//
//   ezy_gba_runner <rom.gba> --screenshot <out.bmp> [frames] [--bios <bios.bin>]
//       Runs `frames` frames (default 60) and saves the screen as a 24-bit BMP. Test ROMs
//       such as jsmolka/gba-tests show their result on screen.
//   --press FRAME:NAME[+NAME...][:FRAMES]  holds buttons (A B Select Start Right Left Up Down R L)
//       from a frame on, 6 frames unless told; may be repeated.
//   --every <frames>  also saves <out>_<frame>.bmp every so many frames.
//   --save <file>  loads the cartridge's save from it, if it exists, and writes it back at the end.
//
// The BIOS is optional; without it the cartridge starts in the state the BIOS leaves.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

#include "../common/press.hpp"
#include "gba/gba.hpp"

namespace {

std::vector<std::uint8_t> read_file(const char* path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void put_u16(std::ofstream& out, std::uint16_t v) { out.write(reinterpret_cast<const char*>(&v), 2); }
void put_u32(std::ofstream& out, std::uint32_t v) { out.write(reinterpret_cast<const char*>(&v), 4); }

std::uint8_t expand5(std::uint16_t c5) { return static_cast<std::uint8_t>((c5 << 3) | (c5 >> 2)); }

// 24-bit uncompressed BMP from BGR555 pixels (bottom-up rows, padded to 4 bytes).
bool write_bmp(const char* path, std::span<const std::uint16_t> pixels, int width, int height) {
    std::ofstream out(path, std::ios::binary);
    if (!out) return false;
    const int row_size = (width * 3 + 3) & ~3;
    const auto data_size = static_cast<std::uint32_t>(row_size * height);
    out.write("BM", 2);
    put_u32(out, 54 + data_size);
    put_u32(out, 0);
    put_u32(out, 54);
    put_u32(out, 40);
    put_u32(out, static_cast<std::uint32_t>(width));
    put_u32(out, static_cast<std::uint32_t>(height));
    put_u16(out, 1);
    put_u16(out, 24);
    put_u32(out, 0);
    put_u32(out, data_size);
    put_u32(out, 2835);
    put_u32(out, 2835);
    put_u32(out, 0);
    put_u32(out, 0);
    std::vector<char> row(static_cast<std::size_t>(row_size), 0);
    for (int y = height - 1; y >= 0; --y) {
        for (int x = 0; x < width; ++x) {
            const std::uint16_t c = pixels[static_cast<std::size_t>(y * width + x)];
            const auto i = static_cast<std::size_t>(x * 3);
            row[i] = static_cast<char>(expand5((c >> 10) & 0x1F));     // B
            row[i + 1] = static_cast<char>(expand5((c >> 5) & 0x1F));  // G
            row[i + 2] = static_cast<char>(expand5(c & 0x1F));         // R
        }
        out.write(row.data(), row_size);
    }
    return static_cast<bool>(out);
}

}  // namespace

int main(int argc, char* argv[]) {
    using ezy::tools::Press;
    static constexpr ezy::tools::ButtonName kButtons[] = {{"A", 1},     {"B", 2},     {"Select", 4}, {"Start", 8},
                                                          {"Right", 16}, {"Left", 32}, {"Up", 64},    {"Down", 128},
                                                          {"R", 256},    {"L", 512}};
    int frames = 60, every = 0;
    std::vector<std::uint8_t> bios;
    std::vector<Press> presses;
    const char* save_path = nullptr;
    bool ok = argc >= 4 && std::strcmp(argv[2], "--screenshot") == 0;
    for (int i = 4; ok && i < argc; ++i) {
        if (std::strcmp(argv[i], "--bios") == 0 && i + 1 < argc) {
            bios = read_file(argv[++i]);
        } else if (std::strcmp(argv[i], "--every") == 0 && i + 1 < argc) {
            every = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--save") == 0 && i + 1 < argc) {
            save_path = argv[++i];
        } else if (std::strcmp(argv[i], "--press") == 0 && i + 1 < argc) {
            const auto press = ezy::tools::parse_press(argv[++i], kButtons);
            if (press) presses.push_back(*press);
            else ok = false;
        } else {
            frames = std::atoi(argv[i]);
        }
    }
    if (!ok) {
        std::cerr << "Usage: ezy_gba_runner <rom.gba> --screenshot <out.bmp> [frames] [--bios <bios.bin>] [--save <file>]\n"
                     "       [--every <frames>] [--press FRAME:NAME[+NAME...][:FRAMES]]...\n";
        return 2;
    }
    const auto rom = read_file(argv[1]);
    auto gba = ezy::gba::Gba::create(rom, bios);
    if (!gba) {
        std::cerr << "Not a valid GBA ROM: " << argv[1] << '\n';
        return 2;
    }
    ezy::gba::Backup& backup = gba->bus().backup();
    std::cout << "Title: " << gba->header().title << " (" << gba->header().game_code
              << "), save: " << ezy::gba::backup_type_name(backup.type()) << '\n';
    if (save_path) {
        const auto save = read_file(save_path);
        if (!save.empty()) std::cout << "Save file " << (backup.load(save) ? "loaded" : "refused") << '\n';
    }
    const auto shot = [&](const std::string& path) {
        if (write_bmp(path.c_str(), gba->bus().ppu().framebuffer(), ezy::gba::kScreenWidth, ezy::gba::kScreenHeight))
            return true;
        std::cerr << "Could not write " << path << '\n';
        return false;
    };
    float peak = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < frames; ++i) {
        gba->bus().set_keys(static_cast<std::uint16_t>(ezy::tools::held(presses, i)));
        gba->run_frame();
        for (const float sample : gba->bus().apu().samples()) peak = std::max(peak, std::abs(sample));
        gba->bus().apu().clear_samples();  // no audio output here: don't let samples pile up
        if (every > 0 && (i + 1) % every == 0) {
            std::string path = argv[3];
            path.insert(path.size() - std::min<std::size_t>(path.size(), 4), "_" + std::to_string(i + 1));
            if (!shot(path)) return 2;
        }
    }
    const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
    if (!shot(argv[3])) return 2;
    if (save_path && backup.persists() && backup.dirty()) {
        const auto data = backup.data();
        std::ofstream(save_path, std::ios::binary)
            .write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        std::cout << "Save file written: " << data.size() << " bytes\n";
    }
    const auto& cpu = gba->cpu();
    std::cout << "Saved " << argv[3] << " after " << frames << " frames (" << frames / elapsed.count()
              << " per second, loudest sample " << peak << "). PC=" << std::hex << cpu.reg(15)
              << (cpu.thumb() ? " (Thumb)" : " (ARM)") << '\n';
    return 0;
}
