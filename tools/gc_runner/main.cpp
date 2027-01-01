// Headless GameCube runner (design, "Runner y ezyemu").
//
//   ezy_gc_runner <disc.iso|.gcm> --fields N [--stats-every N]
//       HLE-boots the disc and runs N fields (default 600), printing the stats every 60 fields
//       by default and at the end. --screenshot saves the XFB as a 24-bit BMP, also when
//       emulation stops. --screenshot-every N adds periodic BMPs and --screenshot-from N
//       sets the first field eligible for those captures.
//       On an unimplemented instruction, MMIO register or disc command
//       it prints the pc, the word or address, and the last --trace PCs executed (default 64),
//       and exits with code 1.
//   --dump-end: debugging; after the run, also prints the pc, the PC trace and the DSP's log
//       (the microcode the DSP ROM booted and the last CPU->DSP mails).
//   --dump-ram <file>: after the run, writes MEM1 as it is, to look at the game's code.
//   --gx-warp: the GX draws on WARP (Direct3D 11's software rasterizer) instead of the PC's
//       graphics card (the default, Direct3D 11 hardware).
//   --profile out.csv [--profile-from N]: instrument interpreter steps and native chains
//       from field N (inclusive). Timers affect performance. Benchmark separately.
//   --gx-profile-from N: report inclusive GX stage times from field N (1-based).
//       Map times include synchronization. Nested stages overlap their parents.
//   --sample out.csv [--sample-from N]: where every thread is, each millisecond from field N on
//       (tools/common/sampler.hpp). --speed-every N: the fields per second of each N fields.
//   --shader-cache file: as ezyemu's, so that a second run does not compile them again.
//   --field-log out.csv: the milliseconds each field took and what was made for the first time in it
//       (shaders, translated blocks, textures), and the waits for the disc, to find short pauses that an average hides.
//   --background-shaders: as ezyemu, draw with the general pixel shader while a new one is compiled.
//   --texture-pack folder: draw with the pictures of a texture pack in Dolphin's format.
//   --dump-textures folder: write there every texture the game draws with, under its name in such a pack.
//   --code-cache file: translate beforehand the code earlier runs needed, and add this one's (as ezyemu).
//   --pace: run at the console's speed, as ezyemu does, using the waits to translate code, and print how
//       late the fields were. --no-prepare: only wait.
//   --general-shaders: always draw with it.
//   --show: have each picture made for a window, as ezyemu does, without one.
//   --remote field:what[+what...][:fields]: as --press, with a Wii Remote: a b one two plus minus home up
//       down left right shake, c z and su sd sl sr of a Nunchuk, x<0-100> y<0-100> where it points, t<degrees> held as a
//       wheel and turned to the right (to the left, 360 less them).
//   --console: print what the game does for its developers. --nunchuk: there is one. --nand folder: the Wii's flash memory (by default one that starts empty).
//   --cpu-jit: run supported blocks through the experimental Gekko JIT.
//   --gc-async-copies: keep EFB copies on the GPU until something reads them (experimental).
//   --gc-idle-skip: skip validated polling loops (experimental).
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../common/sampler.hpp"
#include "gc/card_file.hpp"
#include "gc/disc.hpp"
#include "gc/dsp.hpp"
#include "gc/gamecube.hpp"
#include "gc/gekko/gekko_jit.hpp"
#include "gc/gx/deferred_copies.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"
#include "gc/gx_d3d11/png_file.hpp"
#include "gc/wii/bluetooth.hpp"
#include "gc/wii/ios.hpp"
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

// 16-bit stereo.
bool write_wav(const std::string& path, std::span<const std::int16_t> samples, std::uint32_t rate) {
    std::vector<char> out;
    const auto text = [&](std::string_view t) { out.insert(out.end(), t.begin(), t.end()); };
    const auto put = [&](std::uint32_t value, int bytes) {
        for (int i = 0; i < bytes; ++i) out.push_back(static_cast<char>(value >> (8 * i)));
    };
    const auto size = static_cast<std::uint32_t>(samples.size_bytes());
    text("RIFF"), put(36 + size, 4), text("WAVEfmt "), put(16, 4), put(1, 2), put(2, 2);
    put(rate, 4), put(rate * 4, 4), put(4, 2), put(16, 2), text("data"), put(size, 4);
    for (const std::int16_t s : samples) put(static_cast<std::uint16_t>(s), 2);
    std::ofstream file(path, std::ios::binary);
    file.write(out.data(), static_cast<std::streamsize>(out.size()));
    file.close();
    return static_cast<bool>(file);
}

bool parse_int(const char* text, int& value) {
    const char* end = text + std::strlen(text);
    const auto [ptr, ec] = std::from_chars(text, end, value);
    return ec == std::errc() && ptr == end && value >= 0;
}

// --press: what the pad holds from a field on.
struct Press {
    int from = 0, fields = 6;
    ezy::gc::PadState pad;
};
std::optional<Press> parse_press(const std::string& text) {
    Press press;
    const auto colon = text.find(':');
    if (colon == std::string::npos || !parse_int(text.substr(0, colon).c_str(), press.from)) return std::nullopt;
    std::string names = text.substr(colon + 1);
    if (const auto more = names.find(':'); more != std::string::npos) {
        if (!parse_int(names.substr(more + 1).c_str(), press.fields)) return std::nullopt;
        names.resize(more);
    }
    static const std::map<std::string, std::uint16_t> kButtons = {
        {"left", 0x0001}, {"right", 0x0002}, {"down", 0x0004}, {"up", 0x0008}, {"z", 0x0010}, {"r", 0x0020},
        {"l", 0x0040},    {"a", 0x0100},     {"b", 0x0200},    {"x", 0x0400},  {"y", 0x0800}, {"start", 0x1000}};
    auto& pad = press.pad;
    const std::map<std::string, std::pair<std::uint8_t*, std::uint8_t>> sticks = {
        {"su", {&pad.stick_y, std::uint8_t{228}}}, {"sd", {&pad.stick_y, std::uint8_t{28}}},
        {"sl", {&pad.stick_x, std::uint8_t{28}}},  {"sr", {&pad.stick_x, std::uint8_t{228}}},
        {"cu", {&pad.c_y, std::uint8_t{228}}},     {"cd", {&pad.c_y, std::uint8_t{28}}},
        {"cl", {&pad.c_x, std::uint8_t{28}}},      {"cr", {&pad.c_x, std::uint8_t{228}}}};
    for (std::size_t at = 0; at <= names.size();) {
        const auto end = std::min(names.find('+', at), names.size());
        const auto name = names.substr(at, end - at);
        if (const auto button = kButtons.find(name); button != kButtons.end()) {
            pad.buttons = static_cast<std::uint16_t>(pad.buttons | button->second);
            if (name == "l") pad.trigger_l = 255;
            if (name == "r") pad.trigger_r = 255;
        } else if (const auto stick = sticks.find(name); stick != sticks.end()) {
            *stick->second.first = stick->second.second;
        } else {
            return std::nullopt;
        }
        at = end + 1;
    }
    return press;
}

// --remote.
struct RemotePress {
    int from = 0, fields = 6;
    bool shake = false, turned = false;
    ezy::gc::wii::WiimoteState state;
};
std::optional<RemotePress> parse_remote(const std::string& text) {
    using ezy::gc::wii::WiimoteState;
    RemotePress press;
    const auto colon = text.find(':');
    if (colon == std::string::npos || !parse_int(text.substr(0, colon).c_str(), press.from)) return std::nullopt;
    std::string names = text.substr(colon + 1);
    if (const auto more = names.find(':'); more != std::string::npos) {
        if (!parse_int(names.substr(more + 1).c_str(), press.fields)) return std::nullopt;
        names.resize(more);
    }
    static const std::map<std::string, std::uint16_t> kButtons = {
        {"left", WiimoteState::kLeft}, {"right", WiimoteState::kRight}, {"down", WiimoteState::kDown}, {"up", WiimoteState::kUp},
        {"plus", WiimoteState::kPlus}, {"two", WiimoteState::kTwo},     {"one", WiimoteState::kOne},   {"b", WiimoteState::kB},
        {"a", WiimoteState::kA},       {"minus", WiimoteState::kMinus}, {"home", WiimoteState::kHome}};
    auto& s = press.state;
    for (std::size_t at = 0; at <= names.size();) {
        const auto end = std::min(names.find('+', at), names.size());
        const auto name = names.substr(at, end - at);
        int where = 0;
        if (const auto button = kButtons.find(name); button != kButtons.end()) s.buttons = static_cast<std::uint16_t>(s.buttons | button->second);
        else if (name == "shake") press.shake = true;
        else if (name == "c") s.nunchuk_buttons |= WiimoteState::kC;
        else if (name == "z") s.nunchuk_buttons |= WiimoteState::kZ;
        else if (name == "su") s.stick_y = 1;
        else if (name == "sd") s.stick_y = -1;
        else if (name == "sl") s.stick_x = -1;
        else if (name == "sr") s.stick_x = 1;
        else if (name[0] == 't' && parse_int(name.c_str() + 1, where)) {
            // Held as a wheel, its top at the left and its buttons to the player, and turned to the right.
            const float turn = static_cast<float>(where) * 3.14159265F / 180;
            press.turned = true;
            s.acceleration = {-std::cos(turn), -std::sin(turn), 0};
        }
        else if ((name[0] == 'x' || name[0] == 'y') && parse_int(name.c_str() + 1, where)) {
            s.pointing = true;
            (name[0] == 'x' ? s.point_x : s.point_y) = static_cast<float>(where) / 100;
        } else return std::nullopt;
        at = end + 1;
    }
    return press;
}

// --dump-end.
void print_jit_stats(const ezy::gc::GameCube& gc) {
    if (const auto* jit = gc.cpu_jit()) {
        std::cout << "JIT entries " << jit->entries() << ", continuing a chain " << jit->linked_blocks() << ", translations "
                  << jit->compiled() << ", code bytes " << jit->code_bytes() << " (common paths " << jit->common_code_bytes() << ")" << ", cache flushes " << jit->flushes()
                  << ", partial FIFO stores " << jit->partial_stores() << '\n';
    }
}

void dump_state(ezy::gc::GameCube& gc) {
    print_jit_stats(gc);
    using ezy::gc_runner::hex32;
    std::cout << "pc " << hex32(gc.cpu().pc()) << ", lr " << hex32(gc.cpu().lr()) << '\n';
    const auto& cpu = gc.cpu().state();
    for (std::size_t i = 0; i < 4; ++i) {
        std::cout << "IBAT" << i << ' ' << hex32(cpu.ibat[2 * i]) << ' ' << hex32(cpu.ibat[2 * i + 1]) << " DBAT" << i << ' '
                  << hex32(cpu.dbat[2 * i]) << ' ' << hex32(cpu.dbat[2 * i + 1]) << '\n';
    }
    std::cout << "MSR " << hex32(cpu.msr) << " HID2 " << hex32(cpu.hid2) << " SDR1 " << hex32(cpu.sdr1) << " FPSCR " << hex32(cpu.fpscr) << " segments";
    for (const std::uint32_t segment : cpu.sr) std::cout << ' ' << hex32(segment);
    std::cout << "\npages looked up in the table " << gc.cpu().page_walks() << '\n';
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

bool write_profile(const std::string& path, const ezy::gc::InstructionProfile& profile) {
    std::ofstream out(path);
    out << "mode,pc,word,calls,instructions,ns,burst_calls,burst_ns\n";
    const auto row = [&](const char* mode, std::uint64_t key, const auto& sample) {
        out << mode << ',' << ezy::gc_runner::hex32(static_cast<std::uint32_t>(key >> 32)) << ','
            << ezy::gc_runner::hex32(static_cast<std::uint32_t>(key)) << ',' << sample.calls << ','
            << sample.instructions << ',' << sample.ns << ','
            << sample.burst_calls << ',' << sample.burst_ns << '\n';
    };
    row("native_chain", 0, profile.native);
    row("jit_miss", 0, profile.fallback);
    row("interrupt_or_nonram", 0, profile.interrupt);
    for (const auto& [key, sample] : profile.interpreted) row("interpreter", key, sample);
    out.close();
    return static_cast<bool>(out);
}

int usage() {
    std::cerr << "Usage: ezy_gc_runner <disc.iso|.gcm> --fields N [--stats-every N]\n"
              << "       [--screenshot out.bmp [--screenshot-every N [--screenshot-from N]]]\n"
              << "       [--profile out.csv [--profile-from N]] [--gx-profile-from N]\n"
              << "       [--sample out.csv [--sample-from N] [--sample-guest]] [--speed-every N] [--shader-cache file] [--show] [--field-log out.csv]\n"
              << "       [--background-shaders | --general-shaders] [--code-cache file] [--texture-pack folder] [--dump-textures folder] [--pace [--no-prepare]]\n"
              << "       [--trace N] [--dump-end] [--gx-warp] [--cpu-jit] [--gc-idle-skip] [--gc-dual-core] [--gc-async-copies] [--gc-anisotropic] [--gc-scale 1-4]\n"
              << "       [--wav out.wav] [--card card.raw] [--tolerant] [--press field:button[+button...][:fields]]...\n"
              << "       [--remote field:what[+what...][:fields]]... [--nunchuk] [--nand folder]\n"
              << "       buttons: a b x y z l r start up down left right, su sd sl sr (the stick), cu cd cl cr\n";
    return 2;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) return usage();
    int fields = 600, trace = 64, stats_every = 60, screenshot_every = 0, screenshot_from = 0;
    int profile_from = 0, gx_profile_from = 0, sample_from = 1, speed_every = 0;
    std::string screenshot, profile_path, sample_path, shader_cache, wav, card, field_log_path, code_cache, texture_pack, texture_dump, nand, dump_ram;
    std::vector<Press> presses;
    std::vector<RemotePress> remote_presses;
    bool nunchuk = false, console = false;
    bool tolerant = false, show = false, pace = false, prepare = true, sample_guest = false;
    int scale = 1;
    auto shaders = ezy::gc::gx::PixelShaders::Own;
    bool dump_end = false, gx_warp = false, cpu_jit = false, idle_skip = false, threaded_gx = false, anisotropic = false;
    bool async_copies = false;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--fields" && i + 1 < argc) {
            if (!parse_int(argv[++i], fields)) return usage();
        } else if (arg == "--stats-every" && i + 1 < argc) {
            if (!parse_int(argv[++i], stats_every) || stats_every <= 0) return usage();
        } else if (arg == "--trace" && i + 1 < argc) {
            if (!parse_int(argv[++i], trace)) return usage();
        } else if (arg == "--gx-profile-from" && i + 1 < argc) {
            if (!parse_int(argv[++i], gx_profile_from) || gx_profile_from <= 0) return usage();
        } else if (arg == "--profile" && i + 1 < argc) {
            profile_path = argv[++i];
        } else if (arg == "--profile-from" && i + 1 < argc) {
            if (!parse_int(argv[++i], profile_from) || profile_from <= 0) return usage();
        } else if (arg == "--sample" && i + 1 < argc) {
            sample_path = argv[++i];
        } else if (arg == "--sample-guest") {
            sample_guest = true;
        } else if (arg == "--sample-from" && i + 1 < argc) {
            if (!parse_int(argv[++i], sample_from) || sample_from <= 0) return usage();
        } else if (arg == "--speed-every" && i + 1 < argc) {
            if (!parse_int(argv[++i], speed_every) || speed_every <= 0) return usage();
        } else if (arg == "--shader-cache" && i + 1 < argc) {
            shader_cache = argv[++i];
        } else if (arg == "--dump-end") {
            dump_end = true;
        } else if (arg == "--dump-ram" && i + 1 < argc) {
            dump_ram = argv[++i];
        } else if (arg == "--gx-warp") {
            gx_warp = true;
        } else if (arg == "--cpu-jit") {
            cpu_jit = true;
        } else if (arg == "--gc-anisotropic") {
            anisotropic = true;
        } else if (arg == "--gc-scale" && i + 1 < argc) {
            if (!parse_int(argv[++i], scale) || scale < 1 || scale > 4) return usage();
        } else if (arg == "--gc-async-copies") {
            async_copies = true;
        } else if (arg == "--gc-dual-core") {
            threaded_gx = true;
        } else if (arg == "--gc-idle-skip") {
            idle_skip = true;
        } else if (arg == "--screenshot-every" && i + 1 < argc) {
            if (!parse_int(argv[++i], screenshot_every) || screenshot_every <= 0) return usage();
        } else if (arg == "--screenshot-from" && i + 1 < argc) {
            if (!parse_int(argv[++i], screenshot_from) || screenshot_from <= 0) return usage();
        } else if (arg == "--field-log" && i + 1 < argc) {
            field_log_path = argv[++i];
        } else if (arg == "--background-shaders") {
            shaders = ezy::gc::gx::PixelShaders::Background;
        } else if (arg == "--texture-pack" && i + 1 < argc) {
            texture_pack = argv[++i];
        } else if (arg == "--dump-textures" && i + 1 < argc) {
            texture_dump = argv[++i];
        } else if (arg == "--code-cache" && i + 1 < argc) {
            code_cache = argv[++i];
        } else if (arg == "--pace") {
            pace = true;
        } else if (arg == "--no-prepare") {
            prepare = false;
        } else if (arg == "--general-shaders") {
            shaders = ezy::gc::gx::PixelShaders::General;
        } else if (arg == "--show") {
            show = true;
        } else if (arg == "--tolerant") {
            tolerant = true;
        } else if (arg == "--press" && i + 1 < argc) {
            const auto press = parse_press(argv[++i]);
            if (!press) return usage();
            presses.push_back(*press);
        } else if (arg == "--remote" && i + 1 < argc) {
            const auto press = parse_remote(argv[++i]);
            if (!press) return usage();
            remote_presses.push_back(*press);
        } else if (arg == "--nunchuk") {
            nunchuk = true;
        } else if (arg == "--console") {
            console = true;
        } else if (arg == "--nand" && i + 1 < argc) {
            nand = argv[++i];
        } else if (arg == "--card" && i + 1 < argc) {
            card = argv[++i];
        } else if (arg == "--wav" && i + 1 < argc) {
            wav = argv[++i];
        } else if (arg == "--screenshot" && i + 1 < argc) {
            screenshot = argv[++i];
        } else {
            std::cerr << "Unknown option: " << arg << '\n';
            return usage();
        }
    }
    if (gx_profile_from > fields) return usage();
    if (profile_from && (profile_path.empty() || profile_from > fields)) return usage();
    if (screenshot_every > 0 && screenshot.empty()) return usage();
    if (screenshot_from > 0 && (screenshot_every == 0 || screenshot_from > fields)) return usage();

    std::unique_ptr<ezy::gc::gx::Backend> backend;
    try {
        backend = ezy::gc::gx::make_d3d11_backend(gx_warp, anisotropic, shader_cache, scale, shaders);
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
    if (gc->wii()) {
        if (nand.empty()) {
            nand = (std::filesystem::temp_directory_path() / "ezy_gc_runner_nand").string();
            std::error_code ec;
            std::filesystem::remove_all(nand, ec);
        }
        gc->ios()->set_folder(nand);
        if (console) gc->exi().set_console([](char c) { std::cerr << (c == '\r' ? '\n' : c); });
    }
    if (cpu_jit && !gc->set_cpu_jit(true)) {
        std::cerr << "The experimental GameCube CPU JIT is unavailable in this build.\n";
        return 2;
    }
    if (!code_cache.empty()) gc->set_known_code(ezy::gc::load_known_code(code_cache));
    if (!texture_pack.empty()) {
        if (!gc->set_texture_pack(texture_pack, ezy::gc::gx::read_png)) {
            std::cerr << "There are no textures of a pack in " << texture_pack << '\n';
            return 1;
        }
        std::cout << "Texture pack: " << gc->texture_pack()->size() << " pictures\n";
    }
    if (!texture_dump.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(texture_dump, ec);
        gc->set_texture_seen([&](const ezy::gc::gx::TextureName& name, int w, int h, std::span<const std::uint32_t> rgba) {
            const auto path = std::filesystem::path(texture_dump) / (name.full() + ".png");
            std::error_code ignored;
            if (!std::filesystem::exists(path, ignored)) (void)ezy::gc::gx::write_png(path, w, h, rgba);
        });
    }
    gc->set_tolerant(tolerant);
    gc->set_idle_skip(idle_skip);
    gc->set_threaded_gx(threaded_gx);
    if (async_copies && !gc->set_deferred_copies(true)) {
        std::cerr << "Asynchronous EFB copies are unavailable on this system.\n";
        return 1;
    }
    gc->set_pc_trace(static_cast<std::size_t>(trace));
    gc->dsp().collect_samples(!wav.empty());
    ezy::gc::CardFile card_file(card);
    if (!card.empty()) {
        auto image = card_file.load(gc->disc());
        if (!image) return 1;
        gc->exi().insert_card(std::move(*image));
    }

    // Writes the XFB the VI shows as a BMP.
    auto save_xfb = [&](const std::string& path) {
        const ezy::gc::Image img = gc->xfb();
        const std::vector<char> bmp = encode_bmp(img);
        std::ofstream file(path, std::ios::binary);
        file.write(bmp.data(), static_cast<std::streamsize>(bmp.size()));
        file.close();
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
    bool periodic_capture_failed = false;
    auto& timings = gc->backend().profile;
    timings.enabled = gx_profile_from == 1 || !field_log_path.empty();
    ezy::Sampler sampler;
    bool sampler_failed = false;
    auto speed_since = std::chrono::steady_clock::now();
    // The drawing thread may still add to its totals: a field can show work of the one before.
    using FieldTotals = std::array<std::uint64_t, 12>;
    const auto field_totals = [&]() -> FieldTotals {
        const auto* jit = gc->cpu_jit();
        return {timings.shader.calls, timings.shader.ns, timings.shader_compile.calls, timings.shader_compile.ns,
                jit ? jit->compiled() : 0, jit ? jit->compile_ns() : 0, timings.new_texture.calls, timings.new_texture.ns,
                gc->stats().di_reads, gc->disc().waited_ns(), timings.drain.ns, timings.copy_map.ns};
    };
    std::ofstream field_log;
    FieldTotals field_before{};
    auto field_since = speed_since;
    if (!field_log_path.empty()) {
        field_log.open(field_log_path);
        field_log << "field,late_ms,ms,shaders,shader_ms,compiled,compile_ms,blocks,jit_ms,textures,texture_ms,disc_reads,disc_wait_ms,drain_ms,copy_ms\n";
        if (!field_log) {
            std::cerr << "Could not write " << field_log_path << '\n';
            return 1;
        }
    }
    // --pace: when the next field is due, as GameSession::run() counts it.
    constexpr auto kField = std::chrono::nanoseconds(16'683'350);
    auto due = std::chrono::steady_clock::now() + kField;
    std::vector<double> late;
    if (screenshot_every > 0 || pace || gx_profile_from > 1 || !presses.empty() || gc->wii() || !sample_path.empty() || speed_every > 0 || show ||
        field_log.is_open()) {
        on_field = [&](int field) {
            if (!sample_path.empty() && field == sample_from) sampler_failed = !sampler.start(true);
            if (show) (void)gc->coming_xfb();
            if (pace) late.push_back(std::max(0.0, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - due).count()));
            if (field_log.is_open()) {
                const auto now = std::chrono::steady_clock::now();
                const auto totals = field_totals();
                field_log << field << ',' << (pace ? late.back() : 0.0) << ',' << std::chrono::duration<double, std::milli>(now - field_since).count();
                for (std::size_t i = 0; i < 10; i += 2)
                    field_log << ',' << totals[i] - field_before[i] << ',' << static_cast<double>(totals[i + 1] - field_before[i + 1]) / 1e6;
                for (std::size_t i = 10; i < totals.size(); ++i)
                    field_log << ',' << static_cast<double>(totals[i] - field_before[i]) / 1e6;
                field_log << '\n';
                field_before = totals;
                field_since = now;
            }
            if (speed_every > 0 && field % speed_every == 0) {
                const auto now = std::chrono::steady_clock::now();
                std::cout << "Speed to field " << field << ": "
                          << speed_every / std::chrono::duration<double>(now - speed_since).count() << " fields/s" << std::endl;
                speed_since = now;
            }
            if (pace) {
                if (prepare) gc->prepare_code(due);
                while (std::chrono::steady_clock::now() < due) std::this_thread::yield();  // a sleep may last too long
                due = std::max(due, std::chrono::steady_clock::now() - 4 * kField) + kField;
                if (field_log.is_open()) {
                    field_before = field_totals();
                    field_since = std::chrono::steady_clock::now();
                }
            }
            for (const auto& press : presses) {
                if (field == press.from) gc->set_pad(press.pad);
                if (field == press.from + press.fields) gc->set_pad({});
            }
            if (gc->wii()) {
                ezy::gc::wii::WiimoteState state;
                for (const auto& press : remote_presses) {
                    if (field < press.from || field >= press.from + press.fields) continue;
                    const auto buttons = static_cast<std::uint16_t>(state.buttons | press.state.buttons);
                    const auto extra = static_cast<std::uint8_t>(state.nunchuk_buttons | press.state.nunchuk_buttons);
                    if (press.state.pointing || press.state.stick_x != 0 || press.state.stick_y != 0) state = press.state;
                    state.buttons = buttons;
                    state.nunchuk_buttons = extra;
                    if (press.turned) state.acceleration = press.state.acceleration;
                    if (press.shake) state.acceleration = {(field & 2) ? 2.5F : -2.5F, 0, (field & 2) ? 3.0F : -1.0F};
                }
                state.nunchuk = nunchuk;
                gc->ios()->bluetooth().set_remote(0, state);
            }
            if (field == gx_profile_from - 1) timings.enabled = true;
            if (screenshot_every > 0 && field >= screenshot_from && field % screenshot_every == 0) {
                if (dump_end) {
                    print_jit_stats(*gc);
                    std::cout << "Field " << field << " native " << gc->jit_instructions()
                              << " polling " << gc->idle_instructions() << std::endl;
                }
                const bool saved = save_xfb(stem + "_" + std::to_string(field) + ".bmp");
                periodic_capture_failed |= !saved;
            }
        };
    }

    ezy::gc::InstructionProfile profile;
    const auto report = ezy::gc_runner::run_fields(*gc, fields, std::cout, stats_every, on_field,
                                                   profile_path.empty() ? nullptr : &profile, profile_from);
    // --sample-guest: the native code by the guest block it is for.
    const auto native_name = [&](std::uintptr_t address) {
        std::string name = "Gekko native code";
        if (const auto block = sample_guest && gc->cpu_jit() ? gc->cpu_jit()->block_at(address) : 0u) {
            char text[32];
            std::snprintf(text, sizeof text, " %08X", block);
            name += text;
        }
        return name;
    };
    if (!sample_path.empty() && (sampler_failed || !sampler.write(sample_path, native_name))) {
        std::cerr << "Could not sample the threads\n";
        return 1;
    }
    if (pace) {
        const auto over = [&](double ms) { return std::ranges::count_if(late, [&](double l) { return l > ms; }); };
        std::cout << "Fields late: " << over(1) << " by 1 ms, " << over(8) << " by 8 ms, " << over(16.7) << " by 16.7 ms, worst "
                  << (late.empty() ? 0.0 : *std::ranges::max_element(late)) << " ms\n";
    }
    if (const auto* pack = gc->texture_pack()) {
        const auto counters = pack->counters();
        std::cout << "Texture pack: " << counters.loaded << " pictures read, " << counters.failed << " failed, "
                  << counters.bytes / (1024 * 1024) << " MB, " << gc->textures().pack_textures() << " textures changed\n";
    }
    if (const auto* jit = gc->cpu_jit()) {
        std::cout << "Translated beforehand " << jit->prepared() << " blocks, used " << jit->prepared_used() << ", known "
                  << jit->known_code().size() << ", code bytes " << jit->code_bytes() << ", flushes " << jit->flushes() << '\n';
        if (!code_cache.empty() && !ezy::gc::save_known_code(code_cache, jit->known_code())) {
            std::cerr << "Could not write " << code_cache << '\n';
            return 1;
        }
    }
    if (gx_profile_from) {
        // run_fields can also return after a CPU exception with outstanding draws.
        try {
            gc->set_threaded_gx(false);
        } catch (const std::exception& error) {
            std::cerr << "GX worker failed: " << error.what() << '\n';
            return 1;
        }
        const auto print = [](const char* stage, const auto& sample) {
            std::cout << "GX profile " << stage << " calls=" << sample.calls << " inclusive_ns=" << sample.ns << '\n';
        };
        print("run_cp", timings.run_cp);
        print("load_vertices", timings.load_vertices);
        print("enqueue", timings.enqueue);
        print("drain", timings.drain);
        print("transform", timings.transform);
        print("assemble", timings.assemble);
        print("draw_state", timings.draw_state);
        print("textures", timings.textures);
        print("draw", timings.draw);
        print("submit", timings.submit);
        print("vertex_map", timings.vertex_map);
        print("efb_copy", timings.efb_copy);
        print("efb_map", timings.efb_map);
        print("xfb_map", timings.xfb_map);
        print("copy_map", timings.copy_map);
    }
    if (!profile_path.empty() && !write_profile(profile_path, profile)) {
        std::cerr << "Could not write " << profile_path << '\n';
        return 1;
    }
    if (const auto* deferred = gc->deferred_copies()) {
        const auto& c = deferred->counters();
        std::cout << "EFB copies deferred " << c.deferred << ", never read " << c.dropped << ", written to MEM1 "
                  << c.resolved << ", page faults " << c.faults << " (" << c.stepped << " beside a copy), edges written "
                  << c.edges << ", textures from the GPU " << c.gpu_textures << '\n';
    }
    if (const auto* inserted = gc->exi().card()) {
        card_file.update(*inserted, true);
        std::cout << "Memory card: " << inserted->writes() << " blocks erased or pages written\n";
    }
    if (cpu_jit) std::cerr << "Gekko JIT instructions: " << gc->jit_instructions() << '\n';
    if (idle_skip) std::cerr << "Gekko skipped polling instructions: " << gc->idle_instructions() << '\n';
    if (const auto* omissions = gc->omissions())
        for (const auto& [what, times] : omissions->list()) std::cout << "Left out " << times << " times: " << what << '\n';
    if (dump_end) dump_state(*gc);
    if (!dump_ram.empty()) {
        const auto mem1 = gc->memory().mem1().first(ezy::gc::Memory::kMem1Size);
        const std::vector<std::uint8_t> ram(mem1.begin(), mem1.end());  // a file cannot be written from guarded pages
        std::ofstream(dump_ram, std::ios::binary).write(reinterpret_cast<const char*>(ram.data()), static_cast<std::streamsize>(ram.size()));
    }
    if (!wav.empty() && !write_wav(wav, gc->dsp().samples(), gc->ai().dma_sample_rate())) {
        std::cerr << "Could not write " << wav << '\n';
        return 1;
    }
    if (!screenshot.empty() && !save_xfb(screenshot)) return 1;
    if (periodic_capture_failed) return 1;
    return report.exit_code;
}
