#pragma once

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>

namespace ezy::frontend {

// One emulated console, as seen by the frontend. The main loop, audio, screen texture and
// debugger shell are shared; each console plugs in by implementing this interface.
// Adding GBA later means one more implementation, not a new main().
class System {
public:
    virtual ~System() = default;

    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual int screen_width() const = 0;
    [[nodiscard]] virtual int screen_height() const = 0;
    // Of the picture on the television, width by height.
    [[nodiscard]] virtual float aspect() const { return static_cast<float>(screen_width()) / static_cast<float>(screen_height()); }
    [[nodiscard]] virtual double frame_seconds() const = 0;  // real duration of one emulated frame

    // Why emulation stopped (an unimplemented feature), or empty while it runs. The shell shows
    // it in the window title and counts no frames while it is set.
    [[nodiscard]] virtual std::string_view stop_reason() const { return {}; }

    virtual void run_frame() = 0;
    // The time until `until` is left over before the next frame: for work that would make a later
    // one late.
    virtual void use_spare_time(std::chrono::steady_clock::time_point /*until*/) {}
    virtual void step_instruction() = 0;
    virtual void reset() = 0;

    virtual void handle_key(SDL_Scancode scancode, bool pressed) = 0;
    // Game controllers (SDL gamepad layout). Systems without gamepad support ignore them.
    virtual void handle_gamepad_button(SDL_GamepadButton /*button*/, bool /*pressed*/) {}
    virtual void handle_gamepad_axis(SDL_GamepadAxis /*axis*/, std::int16_t /*value*/) {}
    // The mouse is there in the picture: 0 to 1 from the top left corner.
    virtual void handle_pointer(float /*x*/, float /*y*/) {}
    // The game has the pad's motor on now.
    [[nodiscard]] virtual bool rumble() const { return false; }
    // Lets go of everything held on the keyboard and the pad (a menu takes the input).
    virtual void release_input() {}

    // Save states, where the core has them. Both say whether it worked; a failed load leaves the
    // game as it was.
    [[nodiscard]] virtual bool supports_states() const { return false; }
    virtual bool save_state_to(const std::filesystem::path& /*path*/) { return false; }
    virtual bool load_state_from(const std::filesystem::path& /*path*/) { return false; }

    virtual void render(std::span<std::uint32_t> argb_pixels) const = 0;
    [[nodiscard]] virtual bool sound_active() const = 0;  // for the shared beeper

    // Systems with a real sound chip produce interleaved stereo float samples instead.
    [[nodiscard]] virtual int audio_sample_rate() const { return 0; }  // 0: uses the beeper
    [[nodiscard]] virtual std::span<const float> audio_samples() const { return {}; }
    virtual void clear_audio_samples() {}

    virtual void draw_debug_windows() = 0;  // console-specific ImGui windows
};

}  // namespace ezy::frontend
