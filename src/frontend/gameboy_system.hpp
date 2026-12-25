#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "gb/gameboy.hpp"
#include "system.hpp"

namespace ezy::frontend {

struct GameBoySettings {
    gb::ModelChoice model = gb::ModelChoice::Auto;
    std::optional<std::vector<std::uint8_t>> boot_rom;  // a real CGB boot ROM, if given
    bool color_correction = true;                       // imitate the GBC screen
};

class GameBoySystem final : public System {
public:
    // Returns nullptr if the ROM header can't be parsed (or the boot ROM has the wrong size).
    // If the cartridge has a battery, external RAM is loaded from save_path (when it exists)
    // and written back to it.
    [[nodiscard]] static std::unique_ptr<GameBoySystem> create(std::span<const std::uint8_t> rom,
                                                               std::filesystem::path save_path = {},
                                                               GameBoySettings settings = {});
    // The clock keeps ticking without game writes, so RTC carts always save on exit.
    ~GameBoySystem() override { flush_save(/*force=*/gameboy_->bus().cartridge().has_rtc()); }
    GameBoySystem(const GameBoySystem&) = delete;
    GameBoySystem& operator=(const GameBoySystem&) = delete;

    [[nodiscard]] std::string_view name() const override { return "Game Boy"; }
    [[nodiscard]] int screen_width() const override { return gb::kLcdWidth; }
    [[nodiscard]] int screen_height() const override { return gb::kLcdHeight; }
    [[nodiscard]] double frame_seconds() const override { return gb::kDotsPerFrame / 4'194'304.0; }  // ~59.73 Hz

    void run_frame() override;
    void step_instruction() override { gameboy_->step(); }
    void reset() override;

    void handle_key(SDL_Scancode scancode, bool pressed) override;
    void handle_gamepad_button(SDL_GamepadButton button, bool pressed) override;
    void handle_gamepad_axis(SDL_GamepadAxis axis, std::int16_t value) override;
    [[nodiscard]] bool rumble() const override { return gameboy_->bus().cartridge().rumble_active(); }
    void release_input() override;
    [[nodiscard]] bool supports_states() const override { return true; }
    bool save_state_to(const std::filesystem::path& path) override;
    bool load_state_from(const std::filesystem::path& path) override;
    void render(std::span<std::uint32_t> argb_pixels) const override;
    [[nodiscard]] bool sound_active() const override { return false; }  // uses the APU, not the beeper
    [[nodiscard]] int audio_sample_rate() const override { return gb::Apu::sample_rate(); }
    [[nodiscard]] std::span<const float> audio_samples() const override { return gameboy_->bus().apu().samples(); }
    void clear_audio_samples() override { gameboy_->bus().apu().clear_samples(); }

    void draw_debug_windows() override;

private:
    GameBoySystem(std::vector<std::uint8_t> rom, std::unique_ptr<gb::GameBoy> gameboy, std::filesystem::path save_path,
                  GameBoySettings settings)
        : rom_(std::move(rom)),
          gameboy_(std::move(gameboy)),
          save_path_(std::move(save_path)),
          settings_(std::move(settings)) {}

    // F2 saves and F4 loads <rom>.ss1, next to the .sav.
    // Re-applies the keys held right now (after a reset or loading a state).
    void sync_held_keys();

    [[nodiscard]] bool persists_save() const;
    void load_save();
    // Writes the .sav if save state changed since the last write (or always, if forced).
    void flush_save(bool force = false);

    std::vector<std::uint8_t> rom_;
    std::unique_ptr<gb::GameBoy> gameboy_;
    std::filesystem::path save_path_;
    GameBoySettings settings_;
    int frames_since_flush_ = 0;
    int debug_vram_bank_ = 0;
    std::uint16_t keys_ = 0, pad_keys_ = 0, stick_keys_ = 0;  // held: one bit per kKeymap entry
};

}  // namespace ezy::frontend
