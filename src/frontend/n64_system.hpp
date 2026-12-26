#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <vector>

#include "n64/n64.hpp"
#include "n64/row_pool.hpp"
#include "system.hpp"

namespace ezy::frontend {

class N64System final : public System {
public:
    static constexpr int kCanvasWidth = 640;
    static constexpr int kCanvasHeight = 480;
    static constexpr int kAudioRate = 44100;

    // nullptr if the file isn't an N64 ROM. Save states go next to the ROM (<rom>.ss1), and
    // so do the game's saves, loaded at start and written when they change: the cartridge's
    // EEPROM (<rom>.eep), SRAM (<rom>.sra) or FlashRAM (<rom>.fla) and the Controller Pak (<rom>.mpk).
    // gfx_hle runs F3DEX/F3DLX 0.95 graphics tasks at a high level (Bus::set_gfx_hle);
    // cpu_jit runs the CPU through the JIT (N64::set_cpu_mode), or warns and interprets.
    // rumble puts a Rumble Pak in the controller, unless the game needs the Controller Pak or has
    // already saved to it: only one of them fits.
    // vi_raw shows the framebuffer as it is (N64::image) instead of the VI's filtered output.
    [[nodiscard]] static std::unique_ptr<N64System> create(std::span<const std::uint8_t> rom,
                                                           std::filesystem::path rom_path = {}, bool gfx_hle = false,
                                                           bool cpu_jit = false, bool vi_raw = false, bool rumble = false);
    ~N64System() override { flush_saves(); }

    [[nodiscard]] std::string_view name() const override { return "Nintendo 64"; }
    [[nodiscard]] int screen_width() const override { return kCanvasWidth; }
    [[nodiscard]] int screen_height() const override { return kCanvasHeight; }
    [[nodiscard]] double frame_seconds() const override;

    void run_frame() override;
    void step_instruction() override { n64_->step_interpreted(); }  // one instruction, even with the JIT
    void reset() override;

    void handle_key(SDL_Scancode scancode, bool pressed) override;
    void handle_gamepad_button(SDL_GamepadButton button, bool pressed) override;
    void handle_gamepad_axis(SDL_GamepadAxis axis, std::int16_t value) override;
    [[nodiscard]] bool rumble() const override { return n64_->bus().pif().motor(); }
    void release_input() override;
    [[nodiscard]] bool supports_states() const override { return true; }
    bool save_state_to(const std::filesystem::path& path) override;
    bool load_state_from(const std::filesystem::path& path) override;
    void render(std::span<std::uint32_t> argb_pixels) const override;
    [[nodiscard]] bool sound_active() const override { return false; }
    [[nodiscard]] int audio_sample_rate() const override { return kAudioRate; }
    [[nodiscard]] std::span<const float> audio_samples() const override { return audio_; }
    void clear_audio_samples() override { audio_.clear(); }

    void draw_debug_windows() override;

private:
    N64System(std::vector<std::uint8_t> rom, std::unique_ptr<n64::N64> n64, std::filesystem::path rom_path, bool gfx_hle,
              bool cpu_jit, bool vi_raw, bool rumble)
        : rom_(std::move(rom)), n64_(std::move(n64)), rom_path_(std::move(rom_path)), gfx_hle_(gfx_hle),
          cpu_jit_(cpu_jit), vi_raw_(vi_raw), rumble_(rumble) {}

    void render_raw(std::span<std::uint32_t> argb_pixels) const;

    void update_controller();
    // Moves the AI's samples to audio_, resampled from the AI rate to kAudioRate.
    void collect_audio();
    [[nodiscard]] std::filesystem::path save_path(const char* extension) const;
    void load_saves();  // and picks the pak
    void load_save_files();
    void flush_saves();  // writes the files of the save memories the game wrote since the last time

    std::vector<std::uint8_t> rom_;
    n64::RowPool output_pool_{2};  // before the machine, which uses it to filter the picture
    std::unique_ptr<n64::N64> n64_;
    std::filesystem::path rom_path_;
    bool gfx_hle_ = false;  // kept across resets
    bool cpu_jit_ = false;  // kept across resets
    bool vi_raw_ = false;   // kept across resets
    bool rumble_ = false;   // kept across resets
    mutable n64::Vi::Image frame_;  // render()'s VI output, reused frame to frame
    bool frame_ready_ = false;      // run_frame() has made it already (interlaced fields)
    std::uint16_t buttons_ = 0;
    std::int8_t stick_x_ = 0, stick_y_ = 0;
    std::uint8_t stick_keys_ = 0;  // up, down, left, right held
    std::uint16_t pad_buttons_ = 0;     // from gamepad buttons
    std::uint16_t pad_axis_buttons_ = 0;  // from triggers and the right stick (Z, R, C buttons)
    std::int16_t pad_x_ = 0, pad_y_ = 0;  // left stick, SDL range
    std::vector<float> audio_;
    double resample_phase_ = 0;
    int frames_since_flush_ = 0;
};

}  // namespace ezy::frontend
