#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "gc/card_file.hpp"
#include "gc/gamecube.hpp"
#include "system.hpp"
#include "wii_input.hpp"

namespace ezy::frontend {

// The GameCube in ezyemu (design, "Runner y ezyemu"): a disc image opened by path (it is
// read on demand, never loaded whole), the XFB on a 640x480 screen, controller 1 from the
// keyboard and the gamepad, and what the AI DMA plays.
class GameCubeSystem final : public System {
public:
    static constexpr int kScreenWidth = 640;
    static constexpr int kScreenHeight = 480;
    static constexpr int kAudioRate = 48000;

    struct WiiOptions {
        WiiPad pad = WiiPad::Auto;
        bool wide = false;
    };
    // nullptr (reason on stderr) when the disc cannot be opened or booted.
    [[nodiscard]] static std::unique_ptr<GameCubeSystem> create(const std::filesystem::path& disc,
                                                               bool cpu_jit = false, bool idle_skip = false,
                                                               bool threaded_gx = false, bool anisotropic = false,
                                                               bool async_copies = false,
                                                               const std::filesystem::path& shader_cache = {},
                                                               int scale = 1,
                                                               const std::filesystem::path& card = {},
                                                               bool textures = true, WiiOptions wii = {});
    ~GameCubeSystem() override;

    [[nodiscard]] std::string_view name() const override { return gc_->wii() ? "Wii" : "GameCube"; }
    [[nodiscard]] float aspect() const override { return gc_->wii() && wii_.wide ? 16.0F / 9.0F : 4.0F / 3.0F; }
    [[nodiscard]] int screen_width() const override { return kScreenWidth; }
    [[nodiscard]] int screen_height() const override { return kScreenHeight; }
    [[nodiscard]] double frame_seconds() const override { return 1.001 / 60.0; }  // one NTSC field

    // One field. When emulation stops (an unimplemented instruction, register or disc
    // command), the reason goes to stderr and the debugger window, and the machine stays
    // stopped until a reset.
    void run_frame() override;
    void use_spare_time(std::chrono::steady_clock::time_point until) override { gc_->prepare_code(until); }
    [[nodiscard]] std::string_view stop_reason() const override { return stop_reason_; }
    void step_instruction() override;
    void reset() override;

    void handle_key(SDL_Scancode scancode, bool pressed) override;
    void handle_gamepad_button(SDL_GamepadButton button, bool pressed) override;
    void handle_gamepad_axis(SDL_GamepadAxis axis, std::int16_t value) override;
    void handle_pointer(float x, float y) override { wii_input_.point(x, y); }
    [[nodiscard]] bool rumble() const override;
    void release_input() override;
    void render(std::span<std::uint32_t> argb_pixels) const override;
    [[nodiscard]] gc::Image native_image() const { return gc_->xfb(); }
    [[nodiscard]] gc::GameCube& machine() { return *gc_; }  // until the next reset
    [[nodiscard]] bool sound_active() const override { return false; }
    [[nodiscard]] int audio_sample_rate() const override { return kAudioRate; }
    [[nodiscard]] std::span<const float> audio_samples() const override { return audio_; }
    void clear_audio_samples() override { audio_.clear(); }

    void draw_debug_windows() override;

private:
    GameCubeSystem(std::filesystem::path disc, std::unique_ptr<gc::GameCube> gc, bool cpu_jit, bool idle_skip, bool threaded_gx, bool anisotropic,
                   bool async_copies, std::filesystem::path shader_cache, int scale, const std::filesystem::path& card)
        : disc_(std::move(disc)), gc_(std::move(gc)), cpu_jit_(cpu_jit), idle_skip_(idle_skip), threaded_gx_(threaded_gx), async_copies_(async_copies),
          anisotropic_(anisotropic), shader_cache_(std::move(shader_cache)), scale_(scale) {
        gc_->dsp().collect_samples(true);
        if (!card.empty()) card_.emplace(card);
        insert_card();
        load_code();
    }

    // Runs `body`, catching the machine's errors into stop_reason_.
    template <typename F>
    void guarded(F&& body);
    void update_pad();
    // The Wii's flash memory, in a folder beside the shaders, and how its remote is held.
    void set_up_wii();
    [[nodiscard]] bool plays_remote() const { return gc_->wii() && wii_input_.style() != WiiPad::GameCube; }
    [[nodiscard]] XboxState xbox_state() const;
    // Puts the card in its file into the machine, before it runs.
    void insert_card();
    // Draws with the game's texture pack, if the user has one in the "textures" folder there.
    void load_textures();
    // The code the game ran in other sessions, kept in a file of its own beside the shaders.
    [[nodiscard]] std::filesystem::path code_path() const;
    void load_code();
    void save_code();
    // Moves the samples played to audio_, resampled from the AI's rate to kAudioRate.
    void collect_audio();

    std::filesystem::path disc_;
    std::unique_ptr<gc::GameCube> gc_;
    bool cpu_jit_ = false;
    bool idle_skip_ = false;
    bool threaded_gx_ = false;
    bool async_copies_ = false;
    bool anisotropic_ = false;
    std::filesystem::path shader_cache_;  // empty: none
    int scale_ = 1;
    std::optional<gc::CardFile> card_;  // of slot A
    std::size_t code_blocks_ = 0;  // in the file
    bool textures_ = true;
    WiiOptions wii_;
    WiiInput wii_input_;
    std::unique_ptr<PhoneRemote> phone_;  // where takes_phone()
    bool phone_plays_ = false;            // it was there in the last field
    std::string stop_reason_;  // empty while running
    std::vector<float> audio_;
    double audio_phase_ = 0;              // between last_sample_ and the next one
    std::array<float, 2> last_sample_{};
    std::uint16_t key_buttons_ = 0, pad_buttons_ = 0;  // PadState::buttons layout
    std::uint8_t stick_keys_ = 0, c_keys_ = 0;         // up, down, left, right held
    bool key_l_ = false, key_r_ = false;               // A/S: the triggers pressed fully
    std::int16_t pad_x_ = 0, pad_y_ = 0, pad_cx_ = 0, pad_cy_ = 0;  // SDL range
    std::int16_t pad_l_ = 0, pad_r_ = 0;                            // SDL trigger range 0..32767
};

}  // namespace ezy::frontend
