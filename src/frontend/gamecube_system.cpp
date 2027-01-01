#include "gamecube_system.hpp"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <exception>
#include <iostream>

#include "debug_ui.hpp"
#include "gc/gekko/gekko.hpp"
#include "gc/gx/backend.hpp"
#include "gc/gx_d3d11/d3d11_backend.hpp"
#include "gc/gx_d3d11/png_file.hpp"
#include "gc/pi.hpp"
#include "gc/disc.hpp"
#include "gc/gx/deferred_copies.hpp"
#include "gc/gekko/gekko_jit.hpp"
#include "gc/wii/bluetooth.hpp"

namespace ezy::frontend {

namespace {

// Controller buttons, in gc::PadState's layout (the SI poll's first word).
constexpr std::uint16_t kStart = 0x1000, kY = 0x0800, kX = 0x0400, kB = 0x0200, kA = 0x0100, kL = 0x0040,
                        kR = 0x0020, kZ = 0x0010, kUp = 0x0008, kDown = 0x0004, kRight = 0x0002, kLeft = 0x0001;
// Of the Xbox pad, for the Wii: the GameCube's has none of these.
constexpr std::uint16_t kLb = 0x2000, kView = 0x4000, kGameCubeButtons = 0x1F7F;

struct KeyBinding {
    SDL_Scancode key;
    std::uint16_t bit;
};

// The keyboard as in the N64 (Z/X the main buttons, Q the Z trigger, Return Start, the arrows
// the D-pad, A/S the shoulder triggers, I/J/K/L the stick, T/F/G/H the C stick), plus C/V for
// the GameCube's X and Y.
constexpr std::array<KeyBinding, 10> kKeymap = {{
    {SDL_SCANCODE_Z, kA},
    {SDL_SCANCODE_X, kB},
    {SDL_SCANCODE_C, kX},
    {SDL_SCANCODE_V, kY},
    {SDL_SCANCODE_Q, kZ},
    {SDL_SCANCODE_RETURN, kStart},
    {SDL_SCANCODE_UP, kUp},
    {SDL_SCANCODE_DOWN, kDown},
    {SDL_SCANCODE_LEFT, kLeft},
    {SDL_SCANCODE_RIGHT, kRight},
}};
// Up, down, left, right.
constexpr std::array<SDL_Scancode, 4> kStickKeys = {SDL_SCANCODE_I, SDL_SCANCODE_K, SDL_SCANCODE_J, SDL_SCANCODE_L};
constexpr std::array<SDL_Scancode, 4> kCStickKeys = {SDL_SCANCODE_T, SDL_SCANCODE_G, SDL_SCANCODE_F, SDL_SCANCODE_H};

// The Xbox pad (SDL layout) as the design maps it: A, B, X, Y and Start as named, RB = Z, the
// D-pad; the triggers are the analog L/R (below), the sticks the stick and the C stick.
struct PadBinding {
    SDL_GamepadButton button;
    std::uint16_t bit;
};
constexpr std::array<PadBinding, 12> kPadMap = {{
    {SDL_GAMEPAD_BUTTON_SOUTH, kA},
    {SDL_GAMEPAD_BUTTON_EAST, kB},
    {SDL_GAMEPAD_BUTTON_WEST, kX},
    {SDL_GAMEPAD_BUTTON_NORTH, kY},
    {SDL_GAMEPAD_BUTTON_START, kStart},
    {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kZ},
    {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kLb},
    {SDL_GAMEPAD_BUTTON_BACK, kView},
    {SDL_GAMEPAD_BUTTON_DPAD_UP, kUp},
    {SDL_GAMEPAD_BUTTON_DPAD_DOWN, kDown},
    {SDL_GAMEPAD_BUTTON_DPAD_LEFT, kLeft},
    {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kRight},
}};

// A GameCube stick reaches about +-100 from its centre (128); the triggers run 0..255 and
// click their digital L/R at the end of their travel.
constexpr int kStickRange = 100;
constexpr int kPadDeadZone = 8000;
constexpr int kTriggerClick = 30000;  // SDL trigger value (0..32767) where L/R click

// One axis to the GameCube's raw stick byte. `keys_negative`/`keys_positive`: the keys held;
// the pad wins whenever it is outside its dead zone. `flip`: SDL's Y grows downward.
std::uint8_t stick_byte(std::int16_t pad, bool keys_negative, bool keys_positive, bool flip) {
    int offset = (keys_positive ? kStickRange : 0) - (keys_negative ? kStickRange : 0);
    if (std::abs(pad) >= kPadDeadZone) offset = (flip ? -pad : pad) * kStickRange / 32767;
    return static_cast<std::uint8_t>(128 + std::clamp(offset, -kStickRange, kStickRange));
}

// The GX's device: Direct3D 11 on the graphics card, or WARP (Direct3D's software rasterizer,
// always present on Windows 10/11) when the card's device cannot be created. A WARP failure
// throws gx::BackendError.
std::unique_ptr<gc::gx::Backend> make_gx_backend(bool anisotropic, const std::filesystem::path& shader_cache, int scale) {
    try {
        return gc::gx::make_d3d11_backend(false, anisotropic, shader_cache, scale, gc::gx::PixelShaders::Background);
    } catch (const gc::gx::BackendError& e) {
        std::cerr << "Warning: " << e.what() << "; the GameCube GX falls back to WARP (software).\n";
        return gc::gx::make_d3d11_backend(true, anisotropic, shader_cache, 1, gc::gx::PixelShaders::Background);
    }
}

}  // namespace

std::unique_ptr<GameCubeSystem> GameCubeSystem::create(const std::filesystem::path& disc, bool cpu_jit,
                                                       bool idle_skip, bool threaded_gx, bool anisotropic,
                                                       bool async_copies, const std::filesystem::path& shader_cache, int scale,
                                                       const std::filesystem::path& card, bool textures, WiiOptions wii) {
    // On by default: where one is missing, the game still runs, slower.
    if (cpu_jit && !gc::GekkoJit::available()) {
        std::cerr << "Warning: the GameCube CPU JIT is unavailable in this build; interpreting.\n";
        cpu_jit = false;
    }
    if (async_copies && !gc::gx::DeferredCopies::available()) {
        std::cerr << "Warning: asynchronous GameCube EFB copies are unavailable on this system; drawing at 1x.\n";
        async_copies = false;
        scale = 1;
    }
    std::unique_ptr<gc::GameCube> machine;
    try {
        machine = gc::GameCube::create(disc, make_gx_backend(anisotropic, shader_cache, scale));
    } catch (const gc::gx::BackendError& e) {
        std::cerr << "The GameCube GX device (Direct3D 11, hardware and WARP) could not be created: " << e.what() << '\n';
        return nullptr;
    } catch (const std::exception& e) {
        std::cerr << "The GameCube HLE boot failed: " << e.what() << '\n';
        return nullptr;
    }
    if (!machine) return nullptr;
    machine->set_cpu_jit(cpu_jit);
    machine->set_tolerant(true);
    machine->set_clock(gc::Exi::host_rtc());
    machine->set_idle_skip(idle_skip);
    machine->set_threaded_gx(threaded_gx);
    machine->set_deferred_copies(async_copies);
    machine->disc().warm();
    std::unique_ptr<GameCubeSystem> system(new GameCubeSystem(disc, std::move(machine), cpu_jit, idle_skip, threaded_gx, anisotropic,
                                                              async_copies, shader_cache, scale, card));
    system->textures_ = textures;
    system->wii_ = wii;
    system->set_up_wii();
    system->load_textures();
    return system;
}

template <typename F>
void GameCubeSystem::guarded(F&& body) {
    if (!stop_reason_.empty()) return;
    try {
        body();
    } catch (const std::exception& e) {
        stop_reason_ = e.what();
        std::cerr << "GameCube stopped after " << gc_->stats().instructions << " instructions: " << stop_reason_ << '\n';
    }
}

void GameCubeSystem::set_up_wii() {
    if (!gc_->wii()) return;
    std::error_code ec;
    const auto folder = shader_cache_.empty() ? std::filesystem::temp_directory_path(ec) / "ezyemu-wii" : shader_cache_.parent_path() / "wii";
    gc_->ios()->set_folder(folder, wii_.wide);
    wii_input_ = WiiInput(wii_.pad == WiiPad::Auto ? wii_pad_for(gc_->disc().game_id()) : wii_.pad);
    if (takes_phone(wii_input_.style()) && !phone_) phone_ = std::make_unique<PhoneRemote>();
}

bool GameCubeSystem::rumble() const { return plays_remote() ? gc_->ios()->bluetooth().rumble(0) : gc_->pad_motor(); }

XboxState GameCubeSystem::xbox_state() const {
    const auto held = static_cast<std::uint16_t>(key_buttons_ | pad_buttons_);
    const auto on = [&](std::uint16_t bit) { return (held & bit) != 0; };
    const auto stick = [](std::int16_t pad, bool negative, bool positive) {
        if (std::abs(int{pad}) >= kPadDeadZone) return std::clamp(static_cast<float>(pad) / 32767.0F, -1.0F, 1.0F);
        return (positive ? 1.0F : 0.0F) - (negative ? 1.0F : 0.0F);
    };
    return {.a = on(kA), .b = on(kB), .x = on(kX), .y = on(kY), .lb = on(kLb), .rb = on(kZ), .view = on(kView), .menu = on(kStart),
            .up = on(kUp), .down = on(kDown), .left = on(kLeft), .right = on(kRight),
            .lt = key_l_ || pad_l_ > 16000, .rt = key_r_ || pad_r_ > 16000,
            .left_x = stick(pad_x_, (stick_keys_ & 4) != 0, (stick_keys_ & 8) != 0),
            .left_y = -stick(pad_y_, (stick_keys_ & 1) != 0, (stick_keys_ & 2) != 0),
            .right_x = stick(pad_cx_, (c_keys_ & 4) != 0, (c_keys_ & 8) != 0),
            .right_y = -stick(pad_cy_, (c_keys_ & 1) != 0, (c_keys_ & 2) != 0)};
}

void GameCubeSystem::run_frame() {
    if (gc_->wii()) {
        auto& bluetooth = gc_->ios()->bluetooth();
        const auto phone = phone_ ? phone_->poll(bluetooth.rumble(0)) : std::nullopt;
        if (plays_remote()) bluetooth.set_remote(0, wii_input_.next(xbox_state(), phone));
        // Beside the GameCube pad: the game lets either of them play. Once more when it goes, to let its buttons go.
        else if (phone || phone_plays_) bluetooth.set_remote(0, WiiInput(WiiPad::Phone).next({}, phone));
        phone_plays_ = phone.has_value();
    }
    guarded([this] { gc_->run_field(); });
    if (card_ && gc_->exi().card()) card_->update(*gc_->exi().card());
    collect_audio();
}

std::filesystem::path GameCubeSystem::code_path() const {
    if (shader_cache_.empty() || !gc_->cpu_jit()) return {};
    std::string id = gc_->disc().game_id();
    for (char& c : id)
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'))) c = '_';
    return shader_cache_.parent_path() / "gc-code" / (id + ".bin");
}

void GameCubeSystem::load_textures() {
    if (!textures_ || shader_cache_.empty()) return;
    const auto folder = gc::gx::TexturePack::folder_of(shader_cache_.parent_path() / "textures", gc_->disc().game_id());
    if (gc_->set_texture_pack(folder, gc::gx::read_png))
        std::cerr << "Texture pack: " << gc_->texture_pack()->size() << " pictures in " << folder.string() << '\n';
}

void GameCubeSystem::load_code() {
    const auto path = code_path();
    if (path.empty()) return;
    auto blocks = gc::load_known_code(path);
    code_blocks_ = blocks.size();
    gc_->set_known_code(std::move(blocks));
}

void GameCubeSystem::save_code() {
    const auto path = code_path();
    if (path.empty()) return;
    const auto& blocks = gc_->cpu_jit()->known_code();
    if (blocks.size() == code_blocks_) return;
    if (gc::save_known_code(path, blocks)) code_blocks_ = blocks.size();
    else std::cerr << "Could not write " << path.string() << '\n';
}

GameCubeSystem::~GameCubeSystem() {
    save_code();
    if (card_ && gc_->exi().card()) card_->update(*gc_->exi().card(), true);
}

void GameCubeSystem::insert_card() {
    if (!card_) return;
    if (auto image = card_->load(gc_->disc())) gc_->exi().insert_card(std::move(*image));
}

void GameCubeSystem::collect_audio() {
    gc::Dsp& dsp = gc_->dsp();
    const auto in = dsp.samples();
    const double step = static_cast<double>(gc_->ai().dma_sample_rate()) / kAudioRate;
    for (std::size_t i = 0; i < in.size(); i += 2) {
        const std::array<float, 2> next = {static_cast<float>(in[i]) / 32768.0f, static_cast<float>(in[i + 1]) / 32768.0f};
        for (; audio_phase_ < 1.0; audio_phase_ += step) {
            for (std::size_t side = 0; side < 2; ++side)
                audio_.push_back(last_sample_[side] + static_cast<float>(audio_phase_) * (next[side] - last_sample_[side]));
        }
        audio_phase_ -= 1.0;
        last_sample_ = next;
    }
    dsp.clear_samples();
}

void GameCubeSystem::step_instruction() {
    guarded([this] { gc_->step(); });
}

void GameCubeSystem::reset() {
    save_code();
    if (card_ && gc_->exi().card()) card_->update(*gc_->exi().card(), true);
    try {
        if (auto machine = gc::GameCube::create(disc_, make_gx_backend(anisotropic_, shader_cache_, scale_))) {
            machine->set_tolerant(true);
            machine->set_clock(gc::Exi::host_rtc());
            machine->set_cpu_jit(cpu_jit_);
            machine->set_idle_skip(idle_skip_);
            machine->set_threaded_gx(threaded_gx_);
            machine->set_deferred_copies(async_copies_);
            machine->disc().warm();
            gc_ = std::move(machine);
            if (card_) {
                card_.emplace(card_->path());  // the new card counts its writes from 0
                insert_card();
            }
            set_up_wii();
            load_code();
            load_textures();
            gc_->dsp().collect_samples(true);
            stop_reason_.clear();
        }
    } catch (const gc::gx::BackendError& e) {
        std::cerr << "The GameCube GX device (Direct3D 11, hardware and WARP) could not be created: " << e.what() << '\n';
    } catch (const std::exception& e) {
        std::cerr << "The GameCube HLE boot failed: " << e.what() << '\n';
    }
    update_pad();
}

void GameCubeSystem::update_pad() {
    if (plays_remote()) return;  // run_frame() looks
    gc::PadState pad;
    pad.buttons = static_cast<std::uint16_t>((key_buttons_ | pad_buttons_) & kGameCubeButtons);
    pad.stick_x = stick_byte(pad_x_, (stick_keys_ & 4) != 0, (stick_keys_ & 8) != 0, false);
    pad.stick_y = stick_byte(pad_y_, (stick_keys_ & 2) != 0, (stick_keys_ & 1) != 0, true);
    pad.c_x = stick_byte(pad_cx_, (c_keys_ & 4) != 0, (c_keys_ & 8) != 0, false);
    pad.c_y = stick_byte(pad_cy_, (c_keys_ & 2) != 0, (c_keys_ & 1) != 0, true);
    const auto trigger = [](std::int16_t value, bool key) {
        return key ? std::uint8_t{255} : static_cast<std::uint8_t>(std::clamp(int{value}, 0, 32767) * 255 / 32767);
    };
    pad.trigger_l = trigger(pad_l_, key_l_);
    pad.trigger_r = trigger(pad_r_, key_r_);
    if (key_l_ || pad_l_ >= kTriggerClick) pad.buttons |= kL;
    if (key_r_ || pad_r_ >= kTriggerClick) pad.buttons |= kR;
    gc_->set_pad(pad);
}

void GameCubeSystem::release_input() {
    key_buttons_ = pad_buttons_ = 0;
    stick_keys_ = c_keys_ = 0;
    key_l_ = key_r_ = false;
    pad_x_ = pad_y_ = pad_cx_ = pad_cy_ = pad_l_ = pad_r_ = 0;
    update_pad();
}

void GameCubeSystem::handle_key(SDL_Scancode scancode, bool pressed) {
    for (const auto& [key, bit] : kKeymap) {
        if (key == scancode) key_buttons_ = static_cast<std::uint16_t>(pressed ? key_buttons_ | bit : key_buttons_ & ~bit);
    }
    const auto hold = [&](const std::array<SDL_Scancode, 4>& keys, std::uint8_t& held) {
        for (std::size_t i = 0; i < keys.size(); ++i) {
            if (keys[i] != scancode) continue;
            const auto bit = static_cast<std::uint8_t>(1U << i);
            held = static_cast<std::uint8_t>(pressed ? held | bit : held & ~bit);
        }
    };
    hold(kStickKeys, stick_keys_);
    hold(kCStickKeys, c_keys_);
    if (scancode == SDL_SCANCODE_A) key_l_ = pressed;
    if (scancode == SDL_SCANCODE_S) key_r_ = pressed;
    update_pad();
}

void GameCubeSystem::handle_gamepad_button(SDL_GamepadButton button, bool pressed) {
    for (const auto& [pad_button, bit] : kPadMap) {
        if (pad_button == button) pad_buttons_ = static_cast<std::uint16_t>(pressed ? pad_buttons_ | bit : pad_buttons_ & ~bit);
    }
    update_pad();
}

void GameCubeSystem::handle_gamepad_axis(SDL_GamepadAxis axis, std::int16_t value) {
    switch (axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: pad_x_ = value; break;
        case SDL_GAMEPAD_AXIS_LEFTY: pad_y_ = value; break;
        case SDL_GAMEPAD_AXIS_RIGHTX: pad_cx_ = value; break;
        case SDL_GAMEPAD_AXIS_RIGHTY: pad_cy_ = value; break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: pad_l_ = value; break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: pad_r_ = value; break;
        default: break;
    }
    update_pad();
}

// The XFB (gc::GameCube::xfb: up to 640 wide, the frame's height), nearest-scaled to 640x480.
void GameCubeSystem::render(std::span<std::uint32_t> argb_pixels) const {
    const gc::Image img = gc_->xfb();
    if (img.width <= 0 || img.height <= 0) {
        std::fill(argb_pixels.begin(), argb_pixels.end(), 0xFF000000);
        return;
    }
    if (img.width == kScreenWidth && img.height == kScreenHeight) {
        std::copy(img.argb.begin(), img.argb.end(), argb_pixels.begin());
        return;
    }
    std::array<int, kScreenWidth> source_x{};
    for (int x = 0; x < kScreenWidth; ++x) source_x[x] = x * img.width / kScreenWidth;
    for (int y = 0; y < kScreenHeight; ++y) {
        const int sy = y * img.height / kScreenHeight;
        for (int x = 0; x < kScreenWidth; ++x) {
            const int sx = source_x[x];
            argb_pixels[static_cast<std::size_t>(y * kScreenWidth + x)] =
                img.argb[static_cast<std::size_t>(sy * img.width + sx)];
        }
    }
}

void GameCubeSystem::draw_debug_windows() {
    const gc::Gekko& cpu = gc_->cpu();
    debug_ui::place_window(800, 130, 470, 330);
    ImGui::Begin("Gekko");
    for (int i = 0; i < 32; i += 4) {
        ImGui::Text("r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X", i, cpu.gpr(i), i + 1, cpu.gpr(i + 1), i + 2,
                    cpu.gpr(i + 2), i + 3, cpu.gpr(i + 3));
    }
    ImGui::TextColored(debug_ui::kHighlightPc, "pc %08X", cpu.pc());
    ImGui::Text("lr %08X  ctr %08X  cr %08X", cpu.lr(), cpu.ctr(), cpu.cr());
    ImGui::Text("msr %08X  xer %08X", cpu.msr(), cpu.xer());
    ImGui::End();

    debug_ui::place_window(800, 470, 470, 240);
    ImGui::Begin("GameCube");
    const gc::Stats s = gc_->stats();
    ImGui::Text("fields %llu  instructions %llu", static_cast<unsigned long long>(s.fields),
                static_cast<unsigned long long>(s.instructions));
    ImGui::Text("VI interrupts %llu  DI reads %llu  DSP mails %llu",
                static_cast<unsigned long long>(s.interrupts[gc::Pi::kVi]), static_cast<unsigned long long>(s.di_reads),
                static_cast<unsigned long long>(s.dsp_mails));
    ImGui::Text("FIFO bytes (last field) %llu  primitives %llu", static_cast<unsigned long long>(s.fifo_bytes_last_field),
                static_cast<unsigned long long>(s.gx_primitives_last_field));
    if (!stop_reason_.empty()) ImGui::TextWrapped("Stopped: %s", stop_reason_.c_str());
    ImGui::End();
}

}  // namespace ezy::frontend
