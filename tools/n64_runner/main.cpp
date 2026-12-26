// Headless N64 runner, for test ROMs.
//
//   ezy_n64_runner <rom> --screenshot <out.bmp> [frames]
//       Runs `frames` frames (default 120) and saves the VI image as a 24-bit BMP.
//   ezy_n64_runner <rom> --compare <reference.bmp> [frames]
//       Same, then compares the VI image with a 24-bit BMP of the same size (e.g. a
//       PeterLemon reference .png converted with ffmpeg). Exit code 0 on an exact match;
//       otherwise prints the sizes or the first differing pixel.
//   ezy_n64_runner <rom> --isviewer [seconds]
//       Prints what the ROM writes to the ISViewer port (n64-systemtest) for up to
//       `seconds` of emulated time (default 60). Exit code 0 when n64-systemtest's
//       summary says no base test failed.
//   ezy_n64_runner <rom> --pc [frames]
//       Debugging: prints the CPU's PC and Cause, the RSP, the RDP and the interrupts after
//       each frame (default 10 frames).
// Option, anywhere after the ROM: --pif <file> (a real PIF ROM).
// --rdp-threaded / --rdp-sync selects host execution without changing emulated timing.
// --state-check [frames] compares a cross-mode save/load continuation for 120 frames
// (the other machine swaps the RDP, RSP and CPU modes).
// --cpu-jit runs the CPU through the JIT; --cpu-jit-check also compares each compiled block
// with RAM before running it and stops with an error on a stale one.
// --rdp-trace <file> [--trace-from <frame>] (with --screenshot): writes every RDP command word
// consumed from that frame on, as little-endian uint64, for tools/rdp_trace_diff.
// --vi-output: --screenshot, --series and --benchmark save the VI's filtered 640x480 (PAL
// 640x576) output (N64::output) instead of the framebuffer (N64::image); --benchmark also
// times output(), called once per field.
// --hold NAME[+NAME...][@FIELD] holds controller 1 buttons from field FIELD (default 0) on, for
// --screenshot, --series, --dump-state and --benchmark (warm-up included). Names: A B Z Start Up
// Down Left Right L R CU CD CL CR. --frame-times <csv> (--benchmark) writes field,ms,compile_ms.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <exception>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "n64/cpu/vr4300_jit.hpp"
#include "n64/n64.hpp"
#include "n64/row_pool.hpp"
#include "../common/press.hpp"
#include "benchmark.hpp"
#include "frame_stats.hpp"

namespace {

using ezy::n64::N64;
using ezy::n64::Vi;

// --press bits above the 16 of the controller: the stick, all the way.
constexpr std::uint32_t kStickUp = 1U << 16, kStickDown = 1U << 17, kStickLeft = 1U << 18, kStickRight = 1U << 19;

// What --screenshot, --series and --benchmark save.
Vi::Image picture(const N64& n64, bool vi_output) { return vi_output ? n64.output() : n64.image(); }

std::vector<std::uint8_t> read_file(const char* path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void load_saves(N64& n64, const std::string& prefix) {
    const auto load = [&](const char* extension, auto&& into) {
        const auto data = read_file((prefix + extension).c_str());
        if (!data.empty()) std::cout << prefix << extension << (into(data) ? " loaded\n" : " refused\n");
    };
    load(".eep", [&](const auto& data) { return n64.bus().pif().load_eeprom(data); });
    load(".mpk", [&](const auto& data) { return n64.bus().pif().load_pak(data); });
    load(".sra", [&](const auto& data) { return n64.bus().save().load(data); });
    load(".fla", [&](const auto& data) { return n64.bus().save().load(data); });
}

void write_saves(N64& n64, const std::string& prefix) {
    const auto write = [&](const char* extension, std::span<const std::uint8_t> data) {
        std::ofstream(prefix + extension, std::ios::binary)
            .write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        std::cout << prefix << extension << " written, " << data.size() << " bytes\n";
    };
    const auto& save = n64.bus().save();
    if (n64.bus().pif().eeprom_dirty()) write(".eep", n64.bus().pif().eeprom());
    if (n64.bus().pif().pak_dirty()) write(".mpk", n64.bus().pif().pak());
    if (save.dirty()) write(save.type() == ezy::n64::SaveType::Flash ? ".fla" : ".sra", save.data());
}

void put_u16(std::vector<char>& out, std::uint16_t v) { out.insert(out.end(), reinterpret_cast<char*>(&v), reinterpret_cast<char*>(&v) + 2); }
void put_u32(std::vector<char>& out, std::uint32_t v) { out.insert(out.end(), reinterpret_cast<char*>(&v), reinterpret_cast<char*>(&v) + 4); }

// Minimal 24-bit uncompressed BMP (bottom-up rows, each padded to 4 bytes).
std::vector<char> encode_bmp(const Vi::Image& img) {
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

int run_compare(N64& n64, const char* reference, int frames) {
    const std::vector<std::uint8_t> ref = read_file(reference);
    if (ref.size() < 54) {
        std::cerr << "Could not read " << reference << '\n';
        return 2;
    }
    for (int i = 0; i < frames; ++i) n64.run_frame();
    Vi::Image img = n64.image();
    std::int32_t ref_w = 0, ref_h = 0;
    std::uint32_t offset = 0;
    std::memcpy(&offset, ref.data() + 10, 4);
    std::memcpy(&ref_w, ref.data() + 18, 4);
    std::memcpy(&ref_h, ref.data() + 22, 4);
    // PeterLemon's references of 240-line modes are 480 lines high, every line doubled.
    if (ref_w == img.width && ref_h == img.height * 2) {
        Vi::Image doubled{img.width, img.height * 2, {}};
        for (int y = 0; y < img.height; ++y) {
            const auto row = img.argb.begin() + static_cast<std::ptrdiff_t>(y) * img.width;
            doubled.argb.insert(doubled.argb.end(), row, row + img.width);
            doubled.argb.insert(doubled.argb.end(), row, row + img.width);
        }
        img = std::move(doubled);
    }
    if (ref_w != img.width || ref_h != img.height) {
        std::cout << "Failed: image is " << img.width << "x" << img.height << ", reference " << ref_w << "x" << ref_h
                  << '\n';
        return 1;
    }
    const std::vector<char> mine = encode_bmp(img);
    const int row_size = (img.width * 3 + 3) & ~3;
    for (std::size_t i = 54; i < mine.size(); ++i) {
        const std::size_t r = offset + (i - 54);
        if (r >= ref.size() || static_cast<std::uint8_t>(mine[i]) != ref[r]) {
            const auto pos = static_cast<int>(i - 54);
            std::cout << "Failed: first difference at x=" << (pos % row_size) / 3
                      << " y=" << img.height - 1 - pos / row_size << " after " << frames << " frames\n";
            return 1;
        }
    }
    std::cout << "Passed: " << reference << " after " << frames << " frames\n";
    return 0;
}

int run_isviewer(N64& n64, double seconds) {
    const auto max_cycles = static_cast<std::uint64_t>(seconds * 93'750'000.0);
    std::string all;
    while (n64.cycles() < max_cycles) {
        n64.run_frame();
        const std::string out = n64.bus().take_isviewer_output();
        if (out.empty()) continue;
        std::cout << out << std::flush;
        all += out;
        if (all.find("Finished in") != std::string::npos) {
            // The summary may arrive in more than one ISViewer chunk.
            for (int i = 0; i < 10; ++i) {
                n64.run_frame();
                const std::string more = n64.bus().take_isviewer_output();
                std::cout << more << std::flush;
                all += more;
            }
            break;
        }
    }
    // n64-systemtest's summary (src/tests/mod.rs): "Finished in X.XXs. Base: Failed N of M tests ...".
    return all.find("Base: Failed 0 of") != std::string::npos ? 0 : 1;
}

void print_cpu_jit_stats(const N64& n64) {
    const ezy::n64::Vr4300Jit* jit = n64.cpu_jit();
    if (jit == nullptr) return;
    const auto s = jit->stats();
    std::cout << "CPU JIT: blocks: " << s.compiled << ", in place: " << s.in_place << ", native: " << s.native
              << ", out of block: " << s.out_of_block << ", exits before: " << s.exits_before
              << ", compile ms: " << s.compile_ns / 1e6 << ", invalidations: " << s.invalidations
              << ", flushes: " << s.flushes << ", resume skips: " << s.resume_skips
              << ", compile max ms: " << s.compile_max_ns / 1e6 << ", code bytes: " << s.code_bytes << '\n';
}

// Selects the CPU mode; false (after printing why) when the JIT was asked for and is missing.
bool apply_cpu_mode(N64& n64, bool jit, bool check) {
    if (!n64.set_cpu_mode(jit ? ezy::n64::CpuMode::Jit : ezy::n64::CpuMode::Interpreter)) {
        std::cerr << "This build or host has no CPU JIT\n";
        return false;
    }
    if (jit) n64.cpu_jit()->set_check(check);
    return true;
}

void print_rdp_stats(N64& n64) {
    print_cpu_jit_stats(n64);
    n64.bus().drain_rdp();
    const auto stats = n64.bus().rdp_stats();
    std::cout << "RDP packets: " << stats.submitted << ", waits: " << stats.waits
              << ", queue waits: " << stats.queue_waits << '\n';
    const auto jit=n64.bus().rsp().jit_stats();
    std::cout << "RSP backend: " << (n64.bus().rsp().jit_active() ? "JIT" : "interpreter")
              << ", native: " << jit.native_instructions << ", fallback: " << jit.fallback_instructions
              << ", blocks: " << jit.compiled_blocks << ", compile ms: " << jit.compile_ns/1e6
              << ", reused: " << jit.reused_blocks << ", cache flushes: " << jit.cache_flushes
              << ", skipped DMA wait iterations: " << n64.bus().rsp().skipped_dma_wait_iterations() << '\n';
    const auto check = n64.bus().audio_hle_check();
    if (check.tasks != 0) {
        std::cout << "Audio HLE check: tasks " << check.tasks << ", bytes " << check.bytes << ", mismatched bytes "
                  << check.mismatched_bytes << ", mismatched tasks " << check.mismatched_tasks << '\n';
    }
}

}  // namespace

int run(int raw_argc, char* raw_argv[]) {
    std::vector<char*> args;
    std::vector<std::uint8_t> pif;
    auto rdp_mode = ezy::n64::RdpMode::Synchronous;
    auto rsp_mode = ezy::n64::RspMode::Interpreter;
    int time_from = 0;
    const char* profile_path = nullptr;
    const char* final_state_path = nullptr;
    const char* load_state_path = nullptr;
    std::uint64_t cpu_lead = 0;
    const char* trace_path = nullptr;
    int trace_from = 0;
    bool audio_hle = false, audio_hle_check = false, gfx_hle = false, cpu_jit = false, cpu_jit_check = false;
    bool vi_output = false;
    unsigned long vi_helpers = 0;  // threads besides the main one that filter the picture
    const char* frame_times_path = nullptr;
    std::optional<HoldSpec> hold;
    static constexpr ezy::tools::ButtonName kButtons[] = {
        {"A", 0x8000},   {"B", 0x4000},    {"Z", 0x2000},      {"Start", 0x1000},  {"Up", 0x0800},     {"Down", 0x0400},
        {"Left", 0x0200}, {"Right", 0x0100}, {"L", 0x0020},     {"R", 0x0010},      {"CU", 0x0008},     {"CD", 0x0004},
        {"CL", 0x0002},  {"CR", 0x0001},   {"SU", kStickUp},   {"SD", kStickDown}, {"SL", kStickLeft}, {"SR", kStickRight}};
    std::vector<ezy::tools::Press> presses;
    std::string saves_path;
    for (int i = 0; i < raw_argc; ++i) {
        if (std::strcmp(raw_argv[i], "--pif") == 0 && i + 1 < raw_argc) pif = read_file(raw_argv[++i]);
        else if (std::strcmp(raw_argv[i], "--rdp-threaded") == 0) rdp_mode = ezy::n64::RdpMode::Threaded;
        else if (std::strcmp(raw_argv[i], "--rdp-sync") == 0) rdp_mode = ezy::n64::RdpMode::Synchronous;
        else if (std::strcmp(raw_argv[i], "--rsp-jit") == 0) rsp_mode = ezy::n64::RspMode::Jit;
        else if (std::strcmp(raw_argv[i], "--rsp-interpreter") == 0) rsp_mode = ezy::n64::RspMode::Interpreter;
        else if (std::strcmp(raw_argv[i], "--cpu-jit") == 0) cpu_jit = true;
        else if (std::strcmp(raw_argv[i], "--cpu-jit-check") == 0) cpu_jit = cpu_jit_check = true;
        else if (std::strcmp(raw_argv[i], "--audio-hle") == 0) audio_hle = true;
        else if (std::strcmp(raw_argv[i], "--cpu-lead") == 0 && i + 1 < raw_argc) cpu_lead = std::strtoull(raw_argv[++i], nullptr, 10);
        else if (std::strcmp(raw_argv[i], "--gfx-hle") == 0) gfx_hle = true;
        else if (std::strcmp(raw_argv[i], "--vi-output") == 0) vi_output = true;
        else if (std::strcmp(raw_argv[i], "--vi-helpers") == 0 && i + 1 < raw_argc) vi_helpers = std::strtoul(raw_argv[++i], nullptr, 10);
        else if (std::strcmp(raw_argv[i], "--audio-hle-check") == 0) audio_hle_check = true;
        else if (std::strcmp(raw_argv[i], "--time-from") == 0 && i + 1 < raw_argc) {
            const std::string value = raw_argv[++i];
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), time_from);
            if (error != std::errc{} || end != value.data() + value.size() || time_from < 0) {
                std::cerr << "--time-from requires a nonnegative field index\n"; return 2;
            }
        }
        else if (std::strcmp(raw_argv[i], "--frame-times") == 0 && i + 1 < raw_argc) frame_times_path = raw_argv[++i];
        else if (std::strcmp(raw_argv[i], "--hold") == 0 && i + 1 < raw_argc) {
            hold = parse_hold(raw_argv[++i]);
            if (!hold) { std::cerr << "--hold requires NAME[+NAME...][@FIELD], e.g. A+CU@1500\n"; return 2; }
        }
        else if (std::strcmp(raw_argv[i], "--press") == 0 && i + 1 < raw_argc) {
            const auto press = ezy::tools::parse_press(raw_argv[++i], kButtons);
            if (!press) { std::cerr << "--press requires FIELD:NAME[+NAME...][:FIELDS], e.g. 600:Start or 900:A+SU:30\n"; return 2; }
            presses.push_back(*press);
        }
        else if (std::strcmp(raw_argv[i], "--saves") == 0 && i + 1 < raw_argc) saves_path = raw_argv[++i];
        else if (std::strcmp(raw_argv[i], "--profile") == 0 && i + 1 < raw_argc) profile_path = raw_argv[++i];
        else if (std::strcmp(raw_argv[i], "--dump-final-state") == 0 && i + 1 < raw_argc) final_state_path = raw_argv[++i];
        else if (std::strcmp(raw_argv[i], "--load-state") == 0 && i + 1 < raw_argc) load_state_path = raw_argv[++i];
        else if (std::strcmp(raw_argv[i], "--rdp-trace") == 0 && i + 1 < raw_argc) trace_path = raw_argv[++i];
        else if (std::strcmp(raw_argv[i], "--trace-from") == 0 && i + 1 < raw_argc) {
            const std::string value = raw_argv[++i];
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), trace_from);
            if (error != std::errc{} || end != value.data() + value.size() || trace_from < 0) {
                std::cerr << "--trace-from requires a nonnegative field index\n"; return 2;
            }
        }
        else args.push_back(raw_argv[i]);
    }
    const int argc = static_cast<int>(args.size());
    if (argc < 3) {
        std::cerr << "Usage: ezy_n64_runner <rom> --screenshot <out.bmp> [frames]\n"
                     "       ezy_n64_runner <rom> --compare <reference.bmp> [frames]\n"
                     "       ezy_n64_runner <rom> --series <prefix> <first> <last> <step>\n"
                     "       ezy_n64_runner <rom> --isviewer [seconds]\n"
                     "       ezy_n64_runner <rom> --state-check [frames]\n"
                     "       ezy_n64_runner <rom> --dump-state <out.bin> [frames]\n"
                     "       ezy_n64_runner <rom> --benchmark <out.bmp> <end> --time-from <first>\n"
                     "Benchmark options: --profile <out.csv>, --dump-final-state <out.bin>,\n"
                     "         --frame-times <out.csv> (field,ms,compile_ms per timed field)\n"
                     "Hold buttons: --hold NAME[+NAME...][@FIELD] (A B Z Start Up Down Left Right L R CU CD\n"
                     "         CL CR; from field FIELD, default 0; screenshot, series, dump-state, benchmark)\n"
                     "Press buttons: --press FIELD:NAME[+NAME...][:FIELDS], repeatable (the same names, and SU SD SL SR\n"
                     "         for the stick; 6 fields unless told; screenshot, series and pc)\n"
                     "Saves: --saves <prefix> loads <prefix>.eep, .sra, .fla and .mpk and writes them back (series)\n"
                     "Screenshot options: --rdp-trace <out.bin> [--trace-from <field>]\n"
                     "Screenshot, series and benchmark: --vi-output (save the VI's filtered 640x480\n"
                     "         output instead of the framebuffer; --benchmark also times it)\n"
                     "Options: --load-state <file> (start from a --dump-state file of the same ROM),\n"
                     "         --pif <pif rom>, --rdp-threaded, --rdp-sync, --rsp-jit, --rsp-interpreter,\n"
                     "         --audio-hle, --audio-hle-check (run audio tasks on the RSP and compare),\n"
                     "         --gfx-hle (F3DEX/F3DLX 0.95 graphics tasks in C++, not bit-exact),\n"
                     "         --cpu-jit (the CPU through the JIT), --cpu-jit-check (--cpu-jit, and compare\n"
                     "         every compiled block with RAM before running it),\n"
                     "         --vi-helpers <threads> (they help --vi-output, as in ezyemu, which has 2)\n"
                     "         --cpu-lead <cycles> (with --cpu-jit: how far the CPU may run ahead of the RSP)\n";
        return 2;
    }
    const std::vector<std::uint8_t> rom = read_file(args[1]);
    std::unique_ptr<ezy::n64::RowPool> output_pool;
    if (vi_helpers > 0) output_pool = std::make_unique<ezy::n64::RowPool>(static_cast<unsigned>(std::min(vi_helpers, 16UL)));
    auto n64 = N64::create(rom, pif, rdp_mode, rsp_mode);
    if (n64) n64->bus().set_output_pool(output_pool.get());
    if (!n64) {
        std::cerr << "Not an N64 ROM: " << args[1] << '\n';
        return 2;
    }
    n64->set_cpu_lead(cpu_lead);
    n64->bus().set_audio_hle(audio_hle);
    n64->bus().set_audio_hle_check(audio_hle_check);
    n64->bus().set_gfx_hle(gfx_hle);
    if (!apply_cpu_mode(*n64, cpu_jit, cpu_jit_check)) return 2;
    if (load_state_path) {
        const auto state = read_file(load_state_path);
        if (!n64->load_state(state)) { std::cerr << "Could not load state " << load_state_path << '\n'; return 2; }
    }
    std::cout << "Title: " << n64->cartridge().title() << '\n';
    std::cout << "Save: " << ezy::n64::save_type_name(n64->bus().save_type()) << '\n';
    if (!saves_path.empty()) load_saves(*n64, saves_path);
    std::cout << "RDP: " << (n64->bus().rdp_threaded() ? "threaded" : "synchronous") << '\n';
    std::cout << "RSP: " << (n64->bus().rsp().jit_active() ? "JIT available" : "interpreter") << '\n';
    std::cout << "CPU: " << (n64->cpu_jit() ? (cpu_jit_check ? "JIT (checked)" : "JIT") : "interpreter") << '\n';
    const std::string mode = args[2];
    if (mode != "--benchmark" && (time_from != 0 || profile_path || final_state_path || frame_times_path)) {
        std::cerr << "--time-from, --profile, --dump-final-state and --frame-times require --benchmark\n"; return 2;
    }
    if (vi_output && mode != "--screenshot" && mode != "--series" && mode != "--benchmark") {
        std::cerr << "--vi-output requires --screenshot, --series or --benchmark\n"; return 2;
    }
    if (hold && mode != "--screenshot" && mode != "--series" && mode != "--dump-state" && mode != "--benchmark") {
        std::cerr << "--hold requires --screenshot, --series, --dump-state or --benchmark\n"; return 2;
    }
    const auto press = [&](int field) {
        if (!presses.empty()) {
            const std::uint32_t held = ezy::tools::held(presses, field);
            const auto axis = [&](std::uint32_t plus, std::uint32_t minus) {
                return static_cast<std::int8_t>(((held & plus) ? 80 : 0) - ((held & minus) ? 80 : 0));
            };
            n64->bus().pif().set_buttons(0, static_cast<std::uint16_t>(held), axis(kStickRight, kStickLeft),
                                         axis(kStickUp, kStickDown));
        }
        if (hold && field >= hold->from_field) n64->bus().pif().set_buttons(0, hold->buttons, 0, 0);
    };
    if (mode != "--screenshot" && (trace_path || trace_from != 0)) {
        std::cerr << "--rdp-trace and --trace-from require --screenshot\n"; return 2;
    }
    if (mode == "--benchmark" && argc == 5) {
        int end_frame = 0;
        const std::string value = args[4];
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), end_frame);
        if (error != std::errc{} || end != value.data() + value.size() || end_frame <= time_from) {
            std::cerr << "Benchmark end must be greater than --time-from\n"; return 2;
        }
        if (!benchmark_frames(*n64, time_from, end_frame, profile_path, vi_output, frame_times_path, hold)) return 2;
        const auto bmp = encode_bmp(picture(*n64, vi_output));
        std::ofstream image(args[3], std::ios::binary);
        image.write(bmp.data(), static_cast<std::streamsize>(bmp.size()));
        image.close();
        if (!image) return 2;
        if (final_state_path) {
            const auto state = n64->save_state();
            std::ofstream file(final_state_path, std::ios::binary);
            file.write(reinterpret_cast<const char*>(state.data()), static_cast<std::streamsize>(state.size()));
            file.close();
            if (!file) return 2;
        }
        print_rdp_stats(*n64);
        return 0;
    }
    if (mode == "--screenshot" && argc >= 4) {
        const int frames = argc > 4 ? std::atoi(args[4]) : 120;
        std::vector<std::uint64_t> trace;
        for (int i = 0; i < frames; ++i) {
            if (trace_path && i == trace_from) n64->bus().rdp().set_trace(&trace);
            press(i);
            n64->run_frame();
        }
        if (trace_path) {
            n64->bus().rdp().set_trace(nullptr);
            std::ofstream file(trace_path, std::ios::binary);
            file.write(reinterpret_cast<const char*>(trace.data()), static_cast<std::streamsize>(trace.size() * 8));
            file.close();
            if (!file) return 2;
            std::cout << "Traced " << trace.size() << " RDP words to " << trace_path << '\n';
        }
        const Vi::Image shot = picture(*n64, vi_output);
        const std::vector<char> bmp = encode_bmp(shot);
        std::ofstream(args[3], std::ios::binary).write(bmp.data(), static_cast<std::streamsize>(bmp.size()));
        std::cout << "Saved " << args[3] << " (" << shot.width << "x" << shot.height << ")\n";
        print_rdp_stats(*n64);
        return 0;
    }
    if (mode == "--series" && argc >= 7) {
        // --series <prefix> <first> <last> <step>: one BMP per sampled field, in a single run.
        const int first = std::atoi(args[4]), last = std::atoi(args[5]), step = std::atoi(args[6]);
        if (first < 0 || last < first || step <= 0) { std::cerr << "Bad --series range\n"; return 2; }
        int peak = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 1; i <= last; ++i) {
            press(i - 1);
            n64->run_frame();
            for (const float sample : n64->bus().ai().samples()) peak = std::max(peak, static_cast<int>(std::abs(sample) * 100));
            n64->bus().ai().clear_samples();
            if (i < first || (i - first) % step != 0) continue;
            const std::vector<char> bmp = encode_bmp(picture(*n64, vi_output));
            const std::string path = std::string(args[3]) + std::to_string(i) + ".bmp";
            std::ofstream(path, std::ios::binary).write(bmp.data(), static_cast<std::streamsize>(bmp.size()));
        }
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        std::cout << last / elapsed.count() << " fields per second, loudest sample " << peak << " %\n";
        if (!saves_path.empty()) write_saves(*n64, saves_path);
        return 0;
    }
    if (mode == "--dump-state" && argc >= 4) {
        const int frames=argc>4?std::atoi(args[4]):120;
        for(int i=0;i<frames;++i) { press(i); n64->run_frame(); }
        const auto state=n64->save_state();
        std::ofstream file(args[3],std::ios::binary);
        file.write(reinterpret_cast<const char*>(state.data()),static_cast<std::streamsize>(state.size()));
        file.close();
        if(!file) { std::cerr<<"Could not write "<<args[3]<<'\n'; return 2; }
        std::cout<<"Saved state after "<<frames<<" frames\n";
        print_rdp_stats(*n64);
        return 0;
    }
    if (mode == "--compare" && argc >= 4) {
        const int result = run_compare(*n64, args[3], argc > 4 ? std::atoi(args[4]) : 120);
        print_rdp_stats(*n64);
        return result;
    }
    if (mode == "--state-check") {
        const int frames = argc > 3 ? std::atoi(args[3]) : 300;
        for (int i = 0; i < frames; ++i) n64->run_frame();
        const auto state = n64->save_state();
        const auto other_mode = rdp_mode == ezy::n64::RdpMode::Threaded
            ? ezy::n64::RdpMode::Synchronous : ezy::n64::RdpMode::Threaded;
        const auto other_rsp = rsp_mode == ezy::n64::RspMode::Jit
            ? ezy::n64::RspMode::Interpreter : ezy::n64::RspMode::Jit;
        const auto other = N64::create(rom, pif, other_mode, other_rsp);
        if (!other) return 1;
        other->bus().set_audio_hle(audio_hle);
        other->bus().set_gfx_hle(gfx_hle);
        // Cross the CPU mode when the JIT exists; an explicit --cpu-jit without it already failed above.
        const bool cross_cpu = cpu_jit || other->set_cpu_mode(ezy::n64::CpuMode::Jit);
        if (cross_cpu) {
            if (!apply_cpu_mode(*other, !cpu_jit, cpu_jit_check)) return 1;
        } else {
            other->set_cpu_mode(ezy::n64::CpuMode::Interpreter);
            std::cout << "CPU mode not crossed: this build or host has no CPU JIT\n";
        }
        if (!other->load_state(state) || other->save_state() != state) return 1;
        for (int i = 0; i < 120; ++i) { n64->run_frame(); other->run_frame(); }
        if (n64->save_state() != other->save_state() || n64->image().argb != other->image().argb) {
            std::cerr << "Failed: cross-mode state continuation differs\n";
            return 1;
        }
        std::cout << "Passed: cross-mode state continuation after " << frames << "+120 frames\n";
        print_rdp_stats(*n64);
        return 0;
    }
    if (mode == "--isviewer") return run_isviewer(*n64, argc > 3 ? std::atof(args[3]) : 60.0);
    if (mode == "--pc") {
        const int frames = argc > 3 ? std::atoi(args[3]) : 10;
        for (int i = 0; i < frames; ++i) {
            press(i);
            n64->run_frame();
            std::printf("frame %3d  pc %016llX  cause %08llX  status %08llX  epc %016llX  badvaddr %016llX\n", i,
                        static_cast<unsigned long long>(n64->cpu().pc()),
                        static_cast<unsigned long long>(n64->cpu().cop0().read(ezy::n64::Cop0::kCause)),
                        static_cast<unsigned long long>(n64->cpu().cop0().read(ezy::n64::Cop0::kStatus)),
                        static_cast<unsigned long long>(n64->cpu().cop0().read(ezy::n64::Cop0::kEpc)),
                        static_cast<unsigned long long>(n64->cpu().cop0().read(ezy::n64::Cop0::kBadVAddr)));
            auto& bus = n64->bus();
            std::printf("           sp status %04X pc %03X  dp status %03X current %06X end %06X  mi intr %02X mask %02X\n",
                        bus.read32(0x04040010), bus.read32(0x04080000), bus.read32(0x0410000C), bus.read32(0x04100008),
                        bus.read32(0x04100004), bus.read32(0x04300008), bus.read32(0x0430000C));
        }
        std::cout << n64->bus().take_isviewer_output();
        return 0;
    }
    std::cerr << "Unknown mode " << mode << '\n';
    return 2;
}

int main(int argc, char* argv[]) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {  // e.g. --cpu-jit-check finding a stale block
        std::cerr << "Error: " << e.what() << '\n';
        return 3;
    }
}
