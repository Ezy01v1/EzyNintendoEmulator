// Headless GameCube runner (design, "Runner y ezyemu").
//
//   ezy_gc_runner <disc.iso|.gcm> --fields N [--screenshot out.bmp [--screenshot-every N]] [--trace N]
//       HLE-boots the disc and runs N fields (default 600), printing the stats every 60 fields
//       and at the end. --screenshot saves the XFB (what the VI shows) as a 24-bit BMP, also
//       when emulation stopped. On an unimplemented instruction, MMIO register or disc command
//       it prints the pc, the word or address, and the last --trace PCs executed (default 64),
//       and exits with code 1.
//   --dump-end: debugging; after the run, also prints the pc, the PC trace and the DSP's log
//       (the microcode the DSP ROM booted and the last CPU->DSP mails).
//   --gx-warp: the GX draws on WARP (Direct3D 11's software rasterizer) instead of the PC's
//       graphics card (the default, Direct3D 11 hardware).
#include <charconv>
#include <cstdint>
#include <cstring>
#include <exception>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "gc/dsp.hpp"
#include "gc/gamecube.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"
#include "gc_run.hpp"

namespace {

void put_u16(std::vector<char>& out, std::uint16_t v) {
    out.push_back(static_cast<char>(v & 0xFF));
    out.push_back(static_cast<char>(v >> 8));
}
void put_u32(std::vector<char>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

// Minimal 24-bit uncompressed BMP (bottom-up rows, each padded to 4 bytes), as n64_runner.
std::vector<char> encode_bmp(const ezy::gc::Image& img) {
    const int row_size = (img.width * 3 + 3) & ~3;
    const auto data_size = static_cast<std::uint32_t>(row_size * img.height);
    std::vector<char> out;
    out.push_back('B'), out.push_back('M');
    put_u32(out, 54 + data_size), put_u32(out, 0), put_u32(out, 54), put_u32(out, 40);
    put_u32(out, static_cast<std::uint32_t>(img.width)), put_u32(out, static_cast<std::uint32_t>(img.height));
    put_u16(out, 1), put_u16(out, 24), put_u32(out, 0), put_u32(out, data_size);
    put_u32(out, 2835), put_u32(out, 2835), put_u32(out, 0), put_u32(out, 0);
    for (int y = img.height - 1; y >= 0; --y) {
        std::vector<char> row(static_cast<std::size_t>(row_size), 0);
        for (int x = 0; x < img.width; ++x) {
            const std::uint32_t p = img.argb[static_cast<std::size_t>(y * img.width + x)];
            const auto at = static_cast<std::size_t>(x * 3);
            row[at] = static_cast<char>(p & 0xFF);
            row[at + 1] = static_cast<char>((p >> 8) & 0xFF);
            row[at + 2] = static_cast<char>((p >> 16) & 0xFF);
        }
        out.insert(out.end(), row.begin(), row.end());
    }
    return out;
}

bool parse_int(const char* text, int& value) {
    const char* end = text + std::strlen(text);
    const auto [ptr, ec] = std::from_chars(text, end, value);
    return ec == std::errc() && ptr == end && value >= 0;
}

// --dump-end.
void dump_state(ezy::gc::GameCube& gc) {
    using ezy::gc_runner::hex32;
    std::cout << "pc " << hex32(gc.cpu().pc()) << ", lr " << hex32(gc.cpu().lr()) << '\n';
    const auto pcs = gc.recent_pcs();
    std::cout << "last " << pcs.size() << " pcs, oldest first:\n";
    for (const std::uint32_t pc : pcs) std::cout << "    " << hex32(pc) << '\n';
    if (const auto& ucode = gc.dsp().microcode()) {
        std::cout << "DSP microcode: IRAM image at " << hex32(ucode->iram_mmem_address) << ", IRAM address "
                  << ucode->iram_address << ", IRAM length " << ucode->iram_length << ", DRAM length "
                  << ucode->dram_length << ", start vector " << ucode->init_vector << '\n';
    }
    std::cout << "VI: XFB top " << hex32(gc.vi().xfb_top()) << ", bottom " << hex32(gc.vi().xfb_bottom())
              << ", active lines " << gc.vi().active_lines() << (gc.vi().interlaced() ? ", interlaced" : ", progressive")
              << " | last EFB copy: top-left " << hex32(gc.gx().bp(0x49)) << ", size " << hex32(gc.gx().bp(0x4A))
              << ", destination " << hex32(gc.gx().bp(0x4B) << 5) << ", stride " << (gc.gx().bp(0x4D) << 5)
              << ", y scale " << hex32(gc.gx().bp(0x4E)) << '\n';
    std::cout << "DSP mails CPU->DSP (last " << gc.dsp().mail_log().size() << "):";
    for (const std::uint32_t mail : gc.dsp().mail_log()) std::cout << ' ' << hex32(mail);
    std::cout << '\n';
}

int usage() {
    std::cerr << "Usage: ezy_gc_runner <disc.iso|.gcm> --fields N [--screenshot out.bmp] [--trace N] [--dump-end] [--gx-warp]\n";
    return 2;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) return usage();
    int fields = 600, trace = 64, screenshot_every = 0;
    std::string screenshot;
    bool dump_end = false, gx_warp = false;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--fields" && i + 1 < argc) {
            if (!parse_int(argv[++i], fields)) return usage();
        } else if (arg == "--trace" && i + 1 < argc) {
            if (!parse_int(argv[++i], trace)) return usage();
        } else if (arg == "--dump-end") {
            dump_end = true;
        } else if (arg == "--gx-warp") {
            gx_warp = true;
        } else if (arg == "--screenshot-every" && i + 1 < argc) {
            if (!parse_int(argv[++i], screenshot_every) || screenshot_every <= 0) return usage();
        } else if (arg == "--screenshot" && i + 1 < argc) {
            screenshot = argv[++i];
        } else {
            std::cerr << "Unknown option: " << arg << '\n';
            return usage();
        }
    }
    if (screenshot_every > 0 && screenshot.empty()) return usage();

    std::unique_ptr<ezy::gc::gx::Backend> backend;
    try {
        backend = ezy::gc::gx::make_d3d11_backend(gx_warp);
    } catch (const std::exception& e) {
        std::cerr << "The GX device could not be created: " << e.what() << '\n';
        return 1;
    }
    std::unique_ptr<ezy::gc::GameCube> gc;
    try {
        gc = ezy::gc::GameCube::create(argv[1], std::move(backend));
    } catch (const std::exception& e) {
        std::cerr << "The HLE boot failed: " << e.what() << '\n';
        return 1;
    }
    if (!gc) return 1;  // Disc::open printed why
    gc->set_pc_trace(static_cast<std::size_t>(trace));

    // Writes the XFB the VI shows as a BMP.
    auto save_xfb = [&](const std::string& path) {
        const ezy::gc::Image img = gc->xfb();
        const std::vector<char> bmp = encode_bmp(img);
        std::ofstream file(path, std::ios::binary);
        file.write(bmp.data(), static_cast<std::streamsize>(bmp.size()));
        if (!file) {
            std::cerr << "Could not write " << path << '\n';
            return false;
        }
        std::cout << "XFB " << img.width << "x" << img.height << " saved to " << path << '\n';
        return true;
    };
    // --screenshot-every N: also <out without .bmp>_<field>.bmp every N fields.
    std::string stem = screenshot;
    if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, ".bmp") == 0) stem.resize(stem.size() - 4);
    std::function<void(int)> on_field;
    if (screenshot_every > 0) {
        on_field = [&](int field) {
            if (field % screenshot_every == 0) save_xfb(stem + "_" + std::to_string(field) + ".bmp");
        };
    }

    const ezy::gc_runner::RunReport report = ezy::gc_runner::run_fields(*gc, fields, std::cout, 60, on_field);
    if (dump_end) dump_state(*gc);
    if (!screenshot.empty() && !save_xfb(screenshot)) return 1;
    return report.exit_code;
}
