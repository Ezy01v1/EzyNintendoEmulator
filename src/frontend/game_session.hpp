#pragma once

#include <SDL3/SDL.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "audio_out.hpp"
#include "gpu_screen.hpp"
#include "library.hpp"
#include "picture.hpp"
#include "settings.hpp"
#include "system.hpp"
#include "ui_input.hpp"

namespace ezy::frontend {

inline constexpr int kSlots = 4;

// Slot 1 is the <rom>.ss1 that F2 and F4 have always used.
[[nodiscard]] std::filesystem::path slot_path(const Game& game, int slot);          // slot: 0 to kSlots - 1
[[nodiscard]] std::filesystem::path slot_picture_path(const Game& game, int slot);  // beside it, .png
[[nodiscard]] bool has_states(Console console);

// One game being played: its console, sound, pace and picture. The interface decides when it
// runs and where it is drawn.
class GameSession {
public:
    // nullptr if the game cannot be opened. `folder` is the user's ezyemu folder (compiled shaders).
    [[nodiscard]] static std::unique_ptr<GameSession> open(const Game& game, const ImageSettings& image, SDL_Renderer* renderer,
                                                           const std::filesystem::path& folder, bool rumble);
    ~GameSession();
    GameSession(const GameSession&) = delete;
    GameSession& operator=(const GameSession&) = delete;

    // Runs the frames that are due and refreshes the picture. False if none was.
    bool run();
    // How long until the next frame is due, in seconds.
    [[nodiscard]] double wait_seconds() const;
    // Waits until then, letting the console prepare what it can meanwhile.
    void wait();
    // Pausing lets go of every button and silences the game.
    void set_paused(bool paused);
    [[nodiscard]] bool paused() const { return paused_; }
    void reset();

    void set_gain(float gain) { audio_.set_gain(gain); }
    void set_controls(const ButtonMap& buttons, int dead_zone);
    void key(SDL_Scancode scancode, bool down);
    void pad_button(PadButton button, bool down);
    // The mouse, in the picture: 0 to 1.
    void pointer(float x, float y);
    void pad_axis(SDL_GamepadAxis axis, std::int16_t value);

    // The game has the pad's motor on (never in a pause).
    [[nodiscard]] bool rumble() const { return !paused_ && error_.empty() && system_->rumble(); }

    bool save_slot(int slot);
    bool load_slot(int slot);
    // The picture on the screen now, for a slot or a cover.
    [[nodiscard]] Picture capture() const;

    // The picture, to draw between lock() and unlock() (unlock after the present). May be null.
    [[nodiscard]] SDL_Texture* texture() const { return shared_ ? shared_ : texture_; }
    void lock();
    void unlock();
    [[nodiscard]] float aspect() const;

    [[nodiscard]] const Game& game() const { return game_; }
    [[nodiscard]] std::uint64_t fields() const { return fields_; }  // run since it was opened
    [[nodiscard]] double frame_seconds() const { return system_->frame_seconds(); }
    [[nodiscard]] int sample_rate() const { return system_->audio_sample_rate(); }
    void set_tap(std::vector<float>* samples) { tap_ = samples; }  // a copy of the sound, for tests
    [[nodiscard]] int speed_percent() const { return speed_percent_; }
    // Why the game stopped, or empty.
    [[nodiscard]] std::string stop_reason() const { return error_.empty() ? std::string(system_->stop_reason()) : error_; }

private:
    GameSession(Game game, std::unique_ptr<System> system, SDL_Renderer* renderer, bool smooth);
    void refresh_picture();

    Game game_;
    std::unique_ptr<System> system_;
    SDL_Renderer* renderer_;
    std::optional<GpuScreen> gpu_screen_;  // GameCube: pictures that never leave the GPU
    AudioOut audio_;
    bool smooth_, paused_ = false, locked_ = false;
    SDL_Texture* texture_ = nullptr;  // ours
    SDL_Texture* shared_ = nullptr;   // gpu_screen_'s
    std::vector<gc::gx::SharedPicture> coming_;  // the GPU's next pictures, oldest first
    std::uint64_t last_picture_ = 0;             // the id of the last one seen
    // Shows the newest that is drawn, without making the game wait. False if it has none.
    bool take_picture();
    int texture_width_ = 0, texture_height_ = 0;
    std::vector<std::uint32_t> pixels_;
    ButtonMap buttons_ = kDefaultButtons;
    int dead_zone_ = 0;
    std::string error_;
    std::vector<float>* tap_ = nullptr;
    std::uint64_t fields_ = 0;
    std::uint64_t previous_ = 0, window_start_ = 0;
    double accumulator_ = 0;
    int window_frames_ = 0, speed_percent_ = 0;
};

}  // namespace ezy::frontend
