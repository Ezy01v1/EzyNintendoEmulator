#include "game_session.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <utility>

#include "file_util.hpp"
#include "gameboy_system.hpp"
#include "gamecube_system.hpp"
#include "gba_system.hpp"
#include "host_priority.hpp"
#include "n64_system.hpp"

namespace ezy::frontend {

namespace {

constexpr double kMaxCatchUpSeconds = 0.25;  // as in main.cpp
// Fields the game may be behind and still catch up. Most games do the work of a picture in one
// field and little in the next: forgetting the delay of the first, and then waiting out the second,
// would run them at the pace of the slowest.
constexpr double kMostBehind = 4;

double seconds_since(std::uint64_t counter) {
    return static_cast<double>(SDL_GetPerformanceCounter() - counter) / static_cast<double>(SDL_GetPerformanceFrequency());
}

std::unique_ptr<System> create_system(const Game& game, const ImageSettings& image, const std::filesystem::path& folder,
                                      bool rumble) {
    if (plays_discs(game.console)) {  // read from the disc on demand, never loaded whole
        raise_process_priority();
        return GameCubeSystem::create(game.path, true, true, true, image.gc_anisotropic, true,
                                      folder.empty() ? std::filesystem::path{} : folder / "gc-shaders.bin", image.gc_scale,
                                      game.console == Console::Wii ? std::filesystem::path{} : gc::CardFile::beside(game.path), image.gc_textures,
                                      {static_cast<WiiPad>(image.wii_pad), image.wii_wide});
    }
    std::ifstream file(game.path, std::ios::binary);
    if (!file) return nullptr;
    const std::vector<std::uint8_t> rom(std::istreambuf_iterator<char>(file), {});
    const auto save = std::filesystem::path(game.path).replace_extension(".sav");
    switch (game.console) {
        case Console::GameBoy: {
            GameBoySettings settings;
            settings.color_correction = image.gb_colors;
            return GameBoySystem::create(rom, save, std::move(settings));
        }
        case Console::Gba: return GbaSystem::create(rom, {}, save);
        case Console::N64: return N64System::create(rom, game.path, image.n64_fast, true, !image.n64_filter, rumble);
        default: return nullptr;
    }
}

}  // namespace

std::filesystem::path slot_path(const Game& game, int slot) {
    return std::filesystem::path(game.path).replace_extension(".ss" + std::to_string(slot + 1));
}

std::filesystem::path slot_picture_path(const Game& game, int slot) {
    std::filesystem::path path = slot_path(game, slot);
    return path += ".png";
}

bool has_states(Console console) { return console == Console::GameBoy || console == Console::Gba || console == Console::N64; }

std::unique_ptr<GameSession> GameSession::open(const Game& game, const ImageSettings& image, SDL_Renderer* renderer,
                                               const std::filesystem::path& folder, bool rumble) {
    std::unique_ptr<System> system;
    try {
        system = create_system(game, image, folder, rumble);
    } catch (const std::exception& e) {
        std::cerr << "Could not open " << to_utf8(game.path) << ": " << e.what() << '\n';
    }
    if (!system) return nullptr;
    const bool smooth = plays_discs(game.console) && image.gc_anisotropic;
    return std::unique_ptr<GameSession>(new GameSession(game, std::move(system), renderer, smooth));
}

GameSession::GameSession(Game game, std::unique_ptr<System> system, SDL_Renderer* renderer, bool smooth)
    : game_(std::move(game)), system_(std::move(system)), renderer_(renderer), smooth_(smooth) {
    if (smooth_) gpu_screen_.emplace(renderer_);
    if (!audio_.open(system_->audio_sample_rate()))
        std::cerr << "Audio unavailable, continuing without sound: " << SDL_GetError() << '\n';
    previous_ = window_start_ = SDL_GetPerformanceCounter();
}

GameSession::~GameSession() {
    unlock();
    if (texture_) SDL_DestroyTexture(texture_);
}

double GameSession::wait_seconds() const {
    return std::max(0.0, system_->frame_seconds() - accumulator_ - seconds_since(previous_));
}

void GameSession::wait() {
    constexpr double kMargin = 0.0005;  // what the console does may end a little late
    if (const double spare = wait_seconds() - kMargin; spare > 0 && !paused_)
        system_->use_spare_time(std::chrono::steady_clock::now() +
                                std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(spare)));
    SDL_DelayPrecise(static_cast<std::uint64_t>(wait_seconds() * 1e9));
}

bool GameSession::run() {
    const std::uint64_t now = SDL_GetPerformanceCounter();
    accumulator_ += static_cast<double>(now - previous_) / static_cast<double>(SDL_GetPerformanceFrequency());
    accumulator_ = std::min(accumulator_, kMaxCatchUpSeconds);
    previous_ = now;
    if (paused_ || !stop_reason().empty()) {
        accumulator_ = 0;
        return false;
    }
    // As in main.cpp: when the emulator is slower than real time the game slows down instead of
    // showing one frame out of many, and every GameCube field is shown.
    const double frame = system_->frame_seconds();
    const int max_frames = plays_discs(game_.console) ? 1 : 2;
    bool advanced = false;
    try {
        for (int i = 0; accumulator_ >= frame && i < max_frames; ++i) {
            system_->run_frame();
            accumulator_ -= frame;
            ++window_frames_;
            ++fields_;
            advanced = true;
        }
    } catch (const std::exception& e) {
        error_ = e.what();
        std::cerr << to_utf8(game_.path) << " stopped: " << error_ << '\n';
    }
    accumulator_ = std::min(accumulator_, kMostBehind * frame);
    if (tap_) tap_->insert(tap_->end(), system_->audio_samples().begin(), system_->audio_samples().end());
    audio_.push(system_->audio_samples());
    system_->clear_audio_samples();
    if (const double elapsed = seconds_since(window_start_); elapsed >= 1.0) {
        speed_percent_ = static_cast<int>(100.0 * window_frames_ * frame / elapsed + 0.5);
        window_frames_ = 0;
        window_start_ = SDL_GetPerformanceCounter();
    }
    if (advanced) refresh_picture();
    return advanced;
}

bool GameSession::take_picture() {
    constexpr std::size_t kMostComing = 4;
    auto& machine = static_cast<GameCubeSystem&>(*system_).machine();
    // The first one after something else is waited for: there is nothing to show meanwhile.
    const auto picture = shared_ ? machine.coming_xfb() : machine.shared_xfb();
    if (!picture.handle) {
        coming_.clear();
        last_picture_ = 0;
        shared_ = nullptr;
        return false;
    }
    if (picture.id != last_picture_ && coming_.size() < kMostComing) {
        coming_.push_back(picture);
        last_picture_ = picture.id;
    }
    const auto ready = std::find_if(coming_.rbegin(), coming_.rend(), [&](const auto& p) { return machine.picture_ready(p); });
    if (ready == coming_.rend()) return shared_ != nullptr;
    shared_ = gpu_screen_->texture(*ready);
    coming_.erase(coming_.begin(), ready.base());
    return shared_ != nullptr;
}

void GameSession::refresh_picture() {
    if (gpu_screen_ && take_picture()) return;
    shared_ = nullptr;
    int width = system_->screen_width(), height = system_->screen_height();
    if (smooth_) {
        auto image = static_cast<GameCubeSystem&>(*system_).native_image();
        width = image.width;
        height = image.height;
        pixels_ = std::move(image.argb);
    } else {
        pixels_.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
        system_->render(pixels_);
    }
    if (width <= 0 || height <= 0) return;
    if (!texture_ || width != texture_width_ || height != texture_height_) {
        if (texture_) SDL_DestroyTexture(texture_);
        texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, width, height);
        texture_width_ = width;
        texture_height_ = height;
        if (texture_) {
            SDL_SetTextureScaleMode(texture_, smooth_ ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
            SDL_SetTextureBlendMode(texture_, SDL_BLENDMODE_NONE);
        }
    }
    if (texture_) SDL_UpdateTexture(texture_, nullptr, pixels_.data(), width * static_cast<int>(sizeof(std::uint32_t)));
}

void GameSession::set_paused(bool paused) {
    if (paused == paused_) return;
    paused_ = paused;
    system_->release_input();
    audio_.clear();
    system_->clear_audio_samples();
    accumulator_ = 0;
    previous_ = window_start_ = SDL_GetPerformanceCounter();
    window_frames_ = 0;
}

void GameSession::reset() {
    shared_ = nullptr;
    coming_.clear();
    last_picture_ = 0;
    system_->reset();
    error_.clear();
    // The new machine's pictures may get the handles of the old one's.
    if (gpu_screen_) gpu_screen_.emplace(renderer_);
}

void GameSession::set_controls(const ButtonMap& buttons, int dead_zone) {
    system_->release_input();
    buttons_ = buttons;
    dead_zone_ = dead_zone;
}

void GameSession::key(SDL_Scancode scancode, bool down) { system_->handle_key(scancode, down); }

void GameSession::pad_button(PadButton button, bool down) {
    static constexpr std::array<SDL_GamepadButton, static_cast<std::size_t>(PadButton::Count)> kSdl = {
        SDL_GAMEPAD_BUTTON_SOUTH,         SDL_GAMEPAD_BUTTON_EAST,       SDL_GAMEPAD_BUTTON_WEST,
        SDL_GAMEPAD_BUTTON_NORTH,         SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
        SDL_GAMEPAD_BUTTON_BACK,          SDL_GAMEPAD_BUTTON_START,      SDL_GAMEPAD_BUTTON_DPAD_UP,
        SDL_GAMEPAD_BUTTON_DPAD_DOWN,     SDL_GAMEPAD_BUTTON_DPAD_LEFT,  SDL_GAMEPAD_BUTTON_DPAD_RIGHT};
    system_->handle_gamepad_button(kSdl[static_cast<std::size_t>(mapped(buttons_, button))], down);
}

void GameSession::pointer(float x, float y) { system_->handle_pointer(x, y); }

void GameSession::pad_axis(SDL_GamepadAxis axis, std::int16_t value) {
    const bool trigger = axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
    system_->handle_gamepad_axis(axis, trigger ? value : apply_dead_zone(value, dead_zone_));
}

bool GameSession::save_slot(int slot) {
    if (!system_->supports_states() || !system_->save_state_to(slot_path(game_, slot))) return false;
    const Picture picture = capture();
    if (!write_png(slot_picture_path(game_, slot), picture.width, picture.height, picture.argb))
        std::cerr << "Could not write the picture of slot " << slot + 1 << '\n';  // the state itself is safe
    return true;
}

bool GameSession::load_slot(int slot) {
    if (!system_->supports_states() || !system_->load_state_from(slot_path(game_, slot))) return false;
    error_.clear();
    return true;
}

Picture GameSession::capture() const {
    Picture picture{system_->screen_width(), system_->screen_height(), {}};
    picture.argb.resize(static_cast<std::size_t>(picture.width) * static_cast<std::size_t>(picture.height));
    system_->render(picture.argb);
    return picture;
}

void GameSession::lock() {
    if (shared_ && !locked_) locked_ = gpu_screen_->lock();
}

void GameSession::unlock() {
    if (locked_) gpu_screen_->unlock();
    locked_ = false;
}

float GameSession::aspect() const {
    return system_->aspect();
}

}  // namespace ezy::frontend
