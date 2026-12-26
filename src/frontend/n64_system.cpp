#include "n64_system.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <utility>

#include "debug_ui.hpp"
#include "file_util.hpp"

namespace ezy::frontend {

namespace {

// How often the saves are flushed to disk while running, if the game wrote them (~1 s).
constexpr int kFlushIntervalFrames = 60;

// Controller buttons (joybus read order): A B Z Start Up Down Left Right, -, -, L R,
// C-Up C-Down C-Left C-Right.
struct KeyBinding {
    SDL_Scancode key;
    std::uint16_t bit;
};

constexpr std::array<KeyBinding, 14> kKeymap = {{
    {SDL_SCANCODE_Z, 0x8000},       // A
    {SDL_SCANCODE_X, 0x4000},       // B
    {SDL_SCANCODE_Q, 0x2000},       // Z trigger
    {SDL_SCANCODE_RETURN, 0x1000},  // Start
    {SDL_SCANCODE_UP, 0x0800},
    {SDL_SCANCODE_DOWN, 0x0400},
    {SDL_SCANCODE_LEFT, 0x0200},
    {SDL_SCANCODE_RIGHT, 0x0100},
    {SDL_SCANCODE_A, 0x0020},  // L
    {SDL_SCANCODE_S, 0x0010},  // R
    {SDL_SCANCODE_T, 0x0008},  // C-Up
    {SDL_SCANCODE_G, 0x0004},  // C-Down
    {SDL_SCANCODE_F, 0x0002},  // C-Left
    {SDL_SCANCODE_H, 0x0001},  // C-Right
}};

// I/J/K/L move the analog stick to +-80 (about what a real stick reaches).
constexpr std::array<SDL_Scancode, 4> kStickKeys = {SDL_SCANCODE_I, SDL_SCANCODE_K, SDL_SCANCODE_J, SDL_SCANCODE_L};
constexpr int kStickRange = 80;

// Gamepad (SDL layout, Xbox names): left stick = analog stick, right stick = C buttons,
// LT = Z, RT and RB = R, LB = L. B and Y also give C-Down and C-Left, as many N64 games
// use those as extra action buttons.
struct PadBinding {
    SDL_GamepadButton button;
    std::uint16_t bit;
};

constexpr std::array<PadBinding, 11> kPadMap = {{
    {SDL_GAMEPAD_BUTTON_SOUTH, 0x8000},           // A
    {SDL_GAMEPAD_BUTTON_WEST, 0x4000},            // B
    {SDL_GAMEPAD_BUTTON_START, 0x1000},           // Start
    {SDL_GAMEPAD_BUTTON_DPAD_UP, 0x0800},
    {SDL_GAMEPAD_BUTTON_DPAD_DOWN, 0x0400},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, 0x0200},
    {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, 0x0100},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, 0x0020},   // L
    {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, 0x0010},  // R
    {SDL_GAMEPAD_BUTTON_EAST, 0x0004},            // C-Down
    {SDL_GAMEPAD_BUTTON_NORTH, 0x0002},           // C-Left
}};

constexpr int kPadDeadZone = 8000;
constexpr int kTriggerThreshold = 12000;
constexpr int kCStickThreshold = 16000;

const char* const kGprNames[32] = {"r0", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2",
                                   "t3", "t4", "t5", "t6", "t7", "s0", "s1", "s2", "s3", "s4", "s5",
                                   "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "s8", "ra"};

// A short MIPS disassembly for the debugger: the common opcodes by name, the rest raw.
std::string disassemble(std::uint32_t w) {
    const unsigned op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31;
    const auto imm = static_cast<std::int16_t>(w & 0xFFFF);
    char buf[64];
    const auto r3 = [&](const char* name) { std::snprintf(buf, sizeof buf, "%-7s %s, %s, %s", name, kGprNames[rd], kGprNames[rs], kGprNames[rt]); };
    const auto ri = [&](const char* name) { std::snprintf(buf, sizeof buf, "%-7s %s, %s, %d", name, kGprNames[rt], kGprNames[rs], imm); };
    const auto mem = [&](const char* name) { std::snprintf(buf, sizeof buf, "%-7s %s, %d(%s)", name, kGprNames[rt], imm, kGprNames[rs]); };
    const auto br = [&](const char* name) { std::snprintf(buf, sizeof buf, "%-7s %s, %s, %+d", name, kGprNames[rs], kGprNames[rt], imm * 4 + 4); };
    if (w == 0) return "nop";
    switch (op) {
        case 0x00:
            switch (w & 0x3F) {
                case 0x00: std::snprintf(buf, sizeof buf, "%-7s %s, %s, %u", "sll", kGprNames[rd], kGprNames[rt], sa); return buf;
                case 0x08: std::snprintf(buf, sizeof buf, "%-7s %s", "jr", kGprNames[rs]); return buf;
                case 0x09: std::snprintf(buf, sizeof buf, "%-7s %s", "jalr", kGprNames[rs]); return buf;
                case 0x21: r3("addu"); return buf;
                case 0x23: r3("subu"); return buf;
                case 0x24: r3("and"); return buf;
                case 0x25: r3("or"); return buf;
                case 0x2A: r3("slt"); return buf;
                case 0x2B: r3("sltu"); return buf;
                case 0x2D: r3("daddu"); return buf;
                default: break;
            }
            break;
        case 0x02: std::snprintf(buf, sizeof buf, "%-7s 0x%07X", "j", (w & 0x3FFFFFF) << 2); return buf;
        case 0x03: std::snprintf(buf, sizeof buf, "%-7s 0x%07X", "jal", (w & 0x3FFFFFF) << 2); return buf;
        case 0x04: br("beq"); return buf;
        case 0x05: br("bne"); return buf;
        case 0x09: ri("addiu"); return buf;
        case 0x0C: ri("andi"); return buf;
        case 0x0D: ri("ori"); return buf;
        case 0x0F: std::snprintf(buf, sizeof buf, "%-7s %s, 0x%04X", "lui", kGprNames[rt], w & 0xFFFF); return buf;
        case 0x10: std::snprintf(buf, sizeof buf, "%-7s %s, $%u", rs == 4 ? "mtc0" : rs == 0 ? "mfc0" : "cop0", kGprNames[rt], rd); return buf;
        case 0x20: mem("lb"); return buf;
        case 0x21: mem("lh"); return buf;
        case 0x23: mem("lw"); return buf;
        case 0x24: mem("lbu"); return buf;
        case 0x25: mem("lhu"); return buf;
        case 0x28: mem("sb"); return buf;
        case 0x29: mem("sh"); return buf;
        case 0x2B: mem("sw"); return buf;
        case 0x2F: mem("cache"); return buf;
        case 0x37: mem("ld"); return buf;
        case 0x3F: mem("sd"); return buf;
        default: break;
    }
    std::snprintf(buf, sizeof buf, ".word   0x%08X", w);
    return buf;
}

}  // namespace

namespace {
// The frontend rasterizes on a second thread: same pixels and states as the synchronous
// RDP (checked on MK64), ~15 % faster on a 4-core PC. N64 falls back to synchronous if
// the thread cannot start.
constexpr n64::RdpMode kFrontendRdpMode = n64::RdpMode::Threaded;
// About ten microseconds: more gains nothing (measured on seven games, 64 to 4000 cycles).
constexpr std::uint64_t kCpuLead = 1000;

// Audio tasks of known microcodes run at a high level (MK64: same RDRAM bytes as the RSP
// over 1858 tasks, ~18 % faster). Unknown ones still run on the RSP. Graphics HLE only on
// request (--gfx-hle) until it has been played enough.
std::unique_ptr<n64::N64> create_n64(std::span<const std::uint8_t> rom, bool gfx_hle, bool cpu_jit) {
    auto n64 = n64::N64::create(rom, {}, kFrontendRdpMode, n64::RspMode::Jit);
    if (n64) {
        n64->set_cpu_lead(kCpuLead);
        n64->bus().set_audio_hle(true);
        n64->bus().set_gfx_hle(gfx_hle);
        if (cpu_jit && !n64->set_cpu_mode(n64::CpuMode::Jit)) {
            static bool warned = false;  // create_n64 runs again on every reset
            if (!std::exchange(warned, true))
                std::cerr << "Warning: this build has no CPU JIT; the CPU runs in the interpreter\n";
        }
    }
    return n64;
}
}  // namespace

std::unique_ptr<N64System> N64System::create(std::span<const std::uint8_t> rom, std::filesystem::path rom_path,
                                             bool gfx_hle, bool cpu_jit, bool vi_raw, bool rumble) {
    auto n64 = create_n64(rom, gfx_hle, cpu_jit);
    if (!n64) return nullptr;
    std::unique_ptr<N64System> system(
        new N64System({rom.begin(), rom.end()}, std::move(n64), std::move(rom_path), gfx_hle, cpu_jit, vi_raw, rumble));
    system->n64_->bus().set_output_pool(&system->output_pool_);
    system->load_saves();
    return system;
}

std::filesystem::path N64System::save_path(const char* extension) const {
    return rom_path_.empty() ? std::filesystem::path{} : std::filesystem::path(rom_path_).replace_extension(extension);
}

void N64System::load_saves() {
    load_save_files();
    n64::Pif& pif = n64_->bus().pif();
    pif.set_rumble_pak(rumble_ && !pif.pak_has_notes() && !n64::wants_controller_pak(n64_->cartridge()));
}

void N64System::load_save_files() {
    if (rom_path_.empty()) return;
    // Hands the file's bytes, if there is one, to `load`, which refuses a size that does not fit.
    const auto from_file = [this](const char* extension, auto&& load) {
        const std::filesystem::path path = save_path(extension);
        std::ifstream file(path, std::ios::binary);
        if (!file) return;  // no save yet
        const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>(file), {});
        if (!load(std::span<const std::uint8_t>(data))) {
            std::cerr << "Warning: " << path.string() << " has " << data.size()
                      << " bytes, which is not this game's save memory; ignoring it\n";
        }
    };
    n64::Bus& bus = n64_->bus();
    from_file(".eep", [&](auto data) { return bus.pif().load_eeprom(data); });
    from_file(".mpk", [&](auto data) { return bus.pif().load_pak(data); });
    const n64::SaveType type = bus.save_type();
    if (type == n64::SaveType::Sram || type == n64::SaveType::Unknown)
        from_file(".sra", [&](auto data) { return bus.save().load(data); });
    if (type == n64::SaveType::Flash || type == n64::SaveType::Unknown)
        from_file(".fla", [&](auto data) { return bus.save().load(data); });
}

void N64System::flush_saves() {
    frames_since_flush_ = 0;
    if (rom_path_.empty()) return;
    n64::Pif& pif = n64_->bus().pif();
    n64::CartSave& save = n64_->bus().save();
    if (pif.eeprom_dirty() && write_file_atomically(save_path(".eep"), pif.eeprom())) pif.clear_eeprom_dirty();
    if (pif.pak_dirty() && write_file_atomically(save_path(".mpk"), pif.pak())) pif.clear_pak_dirty();
    const char* const extension = save.type() == n64::SaveType::Flash ? ".fla" : ".sra";
    if (save.dirty() && write_file_atomically(save_path(extension), save.data())) save.clear_dirty();
}

double N64System::frame_seconds() const {
    return n64_->cartridge().region() == n64::Region::Pal ? 1.0 / 50.0 : 1.001 / 60.0;
}

void N64System::run_frame() {
    n64_->run_frame();
    frame_ready_ = false;
    // An interlaced field is half of the lines, and below full speed two fields run for each
    // picture shown: taking only the last one would always refresh the same half.
    constexpr std::uint32_t kViCtrl = 0x04400000, kInterlaced = 1U << 6;
    if (!vi_raw_ && (n64_->bus().read32(kViCtrl) & kInterlaced)) {
        n64_->output(frame_);
        frame_ready_ = true;
    }
    collect_audio();
    if (++frames_since_flush_ >= kFlushIntervalFrames) flush_saves();
}

void N64System::collect_audio() {
    n64::Ai& ai = n64_->bus().ai();
    const auto in = ai.samples();
    const int rate = ai.sample_rate();
    if (rate > 0 && rate < 200'000) {
        const double step = static_cast<double>(rate) / kAudioRate;
        const std::size_t frames = in.size() / 2;
        for (; resample_phase_ < static_cast<double>(frames); resample_phase_ += step) {
            const auto i = static_cast<std::size_t>(resample_phase_) * 2;
            audio_.push_back(in[i]);
            audio_.push_back(in[i + 1]);
        }
        resample_phase_ -= static_cast<double>(frames);
    }
    ai.clear_samples();
}

void N64System::reset() {
    frame_ready_ = false;
    flush_saves();
    n64_ = create_n64(rom_, gfx_hle_, cpu_jit_);
    if (n64_) n64_->bus().set_output_pool(&output_pool_);
    load_saves();
    resample_phase_ = 0;
    update_controller();
}

void N64System::update_controller() {
    stick_x_ = static_cast<std::int8_t>(((stick_keys_ & 8) ? kStickRange : 0) - ((stick_keys_ & 4) ? kStickRange : 0));
    stick_y_ = static_cast<std::int8_t>(((stick_keys_ & 1) ? kStickRange : 0) - ((stick_keys_ & 2) ? kStickRange : 0));
    // The gamepad's left stick wins over the keys whenever it is outside its dead zone.
    const auto analog = [](std::int16_t value) -> int {
        if (std::abs(value) < kPadDeadZone) return 0;
        return value * kStickRange / 32767;
    };
    const int pad_x = analog(pad_x_), pad_y = -analog(pad_y_);  // SDL Y grows downward
    if (pad_x != 0 || pad_y != 0) {
        stick_x_ = static_cast<std::int8_t>(std::clamp(pad_x, -kStickRange, +kStickRange));
        stick_y_ = static_cast<std::int8_t>(std::clamp(pad_y, -kStickRange, +kStickRange));
    }
    const auto all = static_cast<std::uint16_t>(buttons_ | pad_buttons_ | pad_axis_buttons_);
    n64_->bus().pif().set_buttons(0, all, stick_x_, stick_y_);
}

void N64System::handle_gamepad_button(SDL_GamepadButton button, bool pressed) {
    for (const auto& [pad_button, bit] : kPadMap) {
        if (pad_button == button) pad_buttons_ = static_cast<std::uint16_t>(pressed ? pad_buttons_ | bit : pad_buttons_ & ~bit);
    }
    update_controller();
}

void N64System::handle_gamepad_axis(SDL_GamepadAxis axis, std::int16_t value) {
    const auto set = [&](std::uint16_t bit, bool on) {
        pad_axis_buttons_ = static_cast<std::uint16_t>(on ? pad_axis_buttons_ | bit : pad_axis_buttons_ & ~bit);
    };
    switch (axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: pad_x_ = value; break;
        case SDL_GAMEPAD_AXIS_LEFTY: pad_y_ = value; break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: set(0x2000, value > kTriggerThreshold); break;   // Z
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: set(0x0010, value > kTriggerThreshold); break;  // R
        case SDL_GAMEPAD_AXIS_RIGHTX:  // C-Left / C-Right
            set(0x0002, value < -kCStickThreshold);
            set(0x0001, value > kCStickThreshold);
            break;
        case SDL_GAMEPAD_AXIS_RIGHTY:  // C-Up / C-Down
            set(0x0008, value < -kCStickThreshold);
            set(0x0004, value > kCStickThreshold);
            break;
        default: break;
    }
    update_controller();
}

void N64System::release_input() {
    buttons_ = pad_buttons_ = pad_axis_buttons_ = 0;
    stick_keys_ = 0;
    pad_x_ = pad_y_ = 0;
    update_controller();
}

void N64System::handle_key(SDL_Scancode scancode, bool pressed) {
    if (pressed && scancode == SDL_SCANCODE_F2 && !rom_path_.empty()) save_state_to(state_path(rom_path_));
    if (pressed && scancode == SDL_SCANCODE_F4 && !rom_path_.empty()) load_state_from(state_path(rom_path_));
    for (const auto& [key, bit] : kKeymap) {
        if (key == scancode) buttons_ = static_cast<std::uint16_t>(pressed ? buttons_ | bit : buttons_ & ~bit);
    }
    for (std::size_t i = 0; i < kStickKeys.size(); ++i) {
        if (kStickKeys[i] != scancode) continue;
        const auto bit = static_cast<std::uint8_t>(1U << i);
        stick_keys_ = static_cast<std::uint8_t>(pressed ? stick_keys_ | bit : stick_keys_ & ~bit);
    }
    update_controller();
}

// The VI's output (Vi::output): 640x480 is copied as it is; PAL's 640x576 is scaled to 480
// lines (nearest) and to 640 * 480 / 576 = 533 columns, keeping its 4:3 shape, between black
// side bars. Called on the emulation thread, right after run_frame (output() reads RDRAM).
void N64System::render(std::span<std::uint32_t> argb_pixels) const {
    if (vi_raw_) {
        render_raw(argb_pixels);
        return;
    }
    if (!frame_ready_) n64_->output(frame_);
    const n64::Vi::Image& img = frame_;
    if (img.width == kCanvasWidth && img.height == kCanvasHeight) {
        std::copy(img.argb.begin(), img.argb.end(), argb_pixels.begin());
        return;
    }
    std::fill(argb_pixels.begin(), argb_pixels.end(), 0xFF000000);
    if (img.width <= 0 || img.height <= 0) return;
    const int width = std::min(kCanvasWidth, img.width * kCanvasHeight / img.height);
    const int left = (kCanvasWidth - width) / 2;
    for (int y = 0; y < kCanvasHeight; ++y) {
        const int sy = y * img.height / kCanvasHeight;
        for (int x = 0; x < width; ++x) {
            const int sx = x * img.width / width;
            argb_pixels[static_cast<std::size_t>(y * kCanvasWidth + left + x)] =
                img.argb[static_cast<std::size_t>(sy * img.width + sx)];
        }
    }
}

// --vi-raw: the framebuffer itself (Vi::image), nearest-scaled to the whole canvas.
void N64System::render_raw(std::span<std::uint32_t> argb_pixels) const {
    const n64::Vi::Image img = n64_->image();
    if (img.width <= 0 || img.height <= 0) {
        std::fill(argb_pixels.begin(), argb_pixels.end(), 0xFF000000);
        return;
    }
    // Nearest-neighbour scale of the VI image to the 640x480 canvas.
    for (int y = 0; y < kCanvasHeight; ++y) {
        const int sy = y * img.height / kCanvasHeight;
        for (int x = 0; x < kCanvasWidth; ++x) {
            const int sx = x * img.width / kCanvasWidth;
            argb_pixels[static_cast<std::size_t>(y * kCanvasWidth + x)] =
                img.argb[static_cast<std::size_t>(sy * img.width + sx)];
        }
    }
}

bool N64System::save_state_to(const std::filesystem::path& path) {
    if (!write_file_atomically(path, n64_->save_state())) return false;
    std::cerr << "Saved state to " << path.string() << "\n";
    return true;
}

bool N64System::load_state_from(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::cerr << "No save state at " << path.string() << "\n";
        return false;
    }
    const std::vector<std::uint8_t> data(std::istreambuf_iterator<char>(file), {});
    if (!n64_->load_state(data)) {
        std::cerr << path.string() << " is not a save state of this game and version; ignoring it\n";
        return false;
    }
    frame_ready_ = false;
    update_controller();  // the buttons held now, not the ones in the state
    std::cerr << "Loaded state from " << path.string() << "\n";
    return true;
}

void N64System::draw_debug_windows() {
    const n64::Vr4300& cpu = n64_->cpu();
    debug_ui::place_window(800, 130, 470, 330);
    ImGui::Begin("VR4300");
    for (int i = 0; i < 32; i += 2) {
        ImGui::Text("%-2s %016llX  %-2s %016llX", kGprNames[i], static_cast<unsigned long long>(cpu.gpr(i)),
                    kGprNames[i + 1], static_cast<unsigned long long>(cpu.gpr(i + 1)));
    }
    ImGui::Text("HI %016llX  LO %016llX", static_cast<unsigned long long>(cpu.hi()),
                static_cast<unsigned long long>(cpu.lo()));
    ImGui::Text("cycles %llu", static_cast<unsigned long long>(n64_->cycles()));
    ImGui::End();

    debug_ui::place_window(800, 470, 470, 240);
    ImGui::Begin("COP0 / COP1 / code");
    const n64::Cop0& c0 = cpu.cop0();
    ImGui::Text("Status %08llX  Cause %08llX", static_cast<unsigned long long>(c0.read(n64::Cop0::kStatus)),
                static_cast<unsigned long long>(c0.read(n64::Cop0::kCause)));
    ImGui::Text("EPC %016llX  Count %08llX", static_cast<unsigned long long>(c0.read(n64::Cop0::kEpc)),
                static_cast<unsigned long long>(c0.read(n64::Cop0::kCount)));
    ImGui::Text("FCR31 %08X", cpu.cop1().fcr31());
    // Code at PC, when it's in kseg0/kseg1 (no TLB lookups from the debugger).
    const std::uint64_t pc = cpu.pc();
    for (int i = 0; i < 6; ++i) {
        const std::uint64_t addr = pc + static_cast<std::uint64_t>(i) * 4;
        if (addr < 0xFFFFFFFF80000000ULL || addr >= 0xFFFFFFFFC0000000ULL) break;
        const auto word = n64_->bus().read32(static_cast<std::uint32_t>(addr & 0x1FFFFFFF));
        const std::string text = disassemble(word);
        if (i == 0) ImGui::TextColored(debug_ui::kHighlightPc, "%08X  %s", static_cast<std::uint32_t>(addr), text.c_str());
        else ImGui::Text("%08X  %s", static_cast<std::uint32_t>(addr), text.c_str());
    }
    ImGui::End();
}

}  // namespace ezy::frontend
