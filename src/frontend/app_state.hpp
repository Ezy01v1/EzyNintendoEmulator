#pragma once

#include <SDL3/SDL.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "app.hpp"
#include "cover_art.hpp"
#include "game_session.hpp"
#include "library.hpp"
#include "settings.hpp"
#include "ui_draw.hpp"
#include "ui_input.hpp"

namespace ezy::frontend {

// Opened from the desktop, Windows gives the program a console window of its own: closes it. One
// shared with a terminal stays.
void leave_console();
void prepare_script();

// Short tones for moving, choosing and going back.
class MenuSounds {
public:
    ~MenuSounds() {
        if (stream_) SDL_DestroyAudioStream(stream_);
    }
    void open();
    void set_volume(int percent) { volume_ = static_cast<float>(percent) / 100.0F; }
    void move() { play(620, 620, 0.030F); }
    void accept() { play(700, 1050, 0.070F); }
    void back() { play(700, 470, 0.070F); }

private:
    void play(float from, float to, float seconds);
    SDL_AudioStream* stream_ = nullptr;
    float volume_ = 0.5F;
};

// What is on the screen is a stack: panels and dialogs are drawn over the view below them, and
// the top one takes the input. Screens are split over app.cpp (loop, library, game) and
// app_settings.cpp (settings and folders).
class App {
public:
    App(SDL_Window* window, SDL_Renderer* renderer, std::filesystem::path folder);
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    void run();
    // Every screen with sample data, for looking at them without a pad or games.
    bool capture(const std::filesystem::path& folder);
    // Orders for a virtual pad (app_script.cpp).
    void open_script(const std::filesystem::path& orders);

private:
    struct Script;
    enum class View { Boot, Library, Options, Search, Loading, Game, Pause, Slots, Settings, Browser, Dialog };

    struct Item {  // of the options and pause panels
        std::string label;
        std::function<void()> action;
        bool enabled = true, danger = false;
    };
    struct Row {  // of the settings
        enum class Kind { Button, Switch, Slider, Choice, Assign, Info };
        std::string label, help;
        Kind kind = Kind::Button;
        std::function<void(int)> change;  // -1 left, 1 right, 0 the A button
        bool enabled = true;
        bool on = false;                   // Switch
        int value = 0, max = 100;          // Slider
        int choice = 0;                    // Choice
        std::vector<std::string> choices;  // Choice
        std::string text;                  // Button, Assign, Info
    };
    struct Dialog {
        std::string title, text;
        std::vector<Item> buttons;  // the last one is what B does
        bool pad_lost = false;
        int focus = 0;
    };
    struct Entry {  // of the folder browser
        std::filesystem::path path;
        std::string label;
        bool folder = true;
        std::function<void()> action;  // instead of opening it
    };

    // Loop
    void handle(const SDL_Event& event);
    void handle_key(const SDL_KeyboardEvent& key);
    void pad_button(PadButton button, bool down);
    void act(Action action);
    void draw();
    void draw_view(View view);
    void render(bool present);
    bool shoot(const std::filesystem::path& file);
    bool script_step();
    [[nodiscard]] View top() const { return views_.back(); }
    [[nodiscard]] bool playing() const { return session_ && top() == View::Game; }
    void push(View view);
    void pop();
    void toast(std::string text);
    void set_full_screen(bool on);
    void save();
    void ask(Dialog dialog);

    // Library
    void rescan();
    void take_scan();
    void refresh_games();
    void look_for_covers();
    void take_covers();
    [[nodiscard]] GameRecord record(const Game& game) const;
    GameRecord& edit_record(const Game& game);
    [[nodiscard]] std::filesystem::path cover_of(const Game& game) const;
    [[nodiscard]] std::filesystem::path shot_path(const Game& game) const;
    [[nodiscard]] std::vector<const Game*> tab_games() const;
    [[nodiscard]] std::vector<const Game*> recent_games() const;
    [[nodiscard]] const Game* focused_game() const;
    [[nodiscard]] Box grid_cell() const;  // only its size
    [[nodiscard]] int grid_columns() const;
    void act_library(Action action);
    void draw_background(std::optional<Console> console);
    void draw_library();
    void draw_tabs();
    void draw_home();
    void draw_grid();
    Box draw_tile(const Game& game, const Box& box, bool focused, std::string_view key);
    void draw_no_folder();
    void draw_no_games();
    [[nodiscard]] std::vector<Item> option_items();
    void open_options(const Game& game);
    void draw_options();
    void act_search(Action action);
    void type(std::string_view character);
    [[nodiscard]] std::vector<const Game*> search_results() const;
    void draw_search();
    void act_items(Action action, const std::vector<Item>& items, int& focus);
    void draw_items(const std::vector<Item>& items, int focus, const Box& first, std::string_view key);

    // Game
    void play(const Game& game, int slot = -1);
    void open_session();
    void close_session();
    void open_pause();
    void resume();
    void apply_sound();
    [[nodiscard]] std::vector<Item> pause_items();
    void act_slots(Action action);
    void draw_boot();
    void draw_loading();
    void draw_game();
    void draw_pause();
    void draw_slots();
    void act_dialog(Action action);
    void draw_dialog();

    // Settings
    void open_settings(std::optional<Game> game = std::nullopt);
    [[nodiscard]] std::vector<Row> rows();
    void image_rows(std::vector<Row>& out, ImageSettings image, std::optional<Console> only,
                    const std::function<void(const ImageSettings&)>& set);
    [[nodiscard]] Row textures_row(const std::optional<Game>& game);
    void act_settings(Action action);
    void draw_settings();
    void draw_row(const Row& row, const Box& box, bool focused);
    void open_browser(std::optional<Game> cover_for = std::nullopt);
    void browse(const std::filesystem::path& path);
    void use_folder(const std::filesystem::path& path);
    void act_browser(Action action);
    void draw_browser();

    [[nodiscard]] std::string clock_text() const;
    [[nodiscard]] double now() const;

    SDL_Window* window_;
    SDL_Renderer* renderer_;
    std::filesystem::path folder_, settings_path_;
    std::shared_ptr<Script> script_;
    Settings settings_;
    Ui ui_;
    MenuSounds sounds_;
    Navigator nav_;
    PauseChord chord_;
    std::vector<View> views_{View::Boot};
    bool running_ = true, full_screen_ = false, sample_ = false;
    std::map<SDL_JoystickID, SDL_Gamepad*> pads_;
    bool rumbling_ = false;
    double rumble_asked_ = 0;
    void update_rumble();
    float stick_x_ = 0, stick_y_ = 0;
    std::string toast_;
    double toast_until_ = 0, boot_start_ = 0;
    std::vector<Dialog> dialogs_;  // one per View::Dialog in the stack

    // Library
    struct Scan {
        std::vector<Game> games;
        std::map<std::string, int> counts;  // per folder; -1 = the folder is missing
    };
    std::mutex scan_mutex_;
    std::optional<Scan> scan_done_;
    bool scanning_ = false;
    Scan scan_;
    std::vector<Game> games_;                             // shown, favourites first
    std::map<std::filesystem::path, std::filesystem::path> beside_;  // images found next to games
    std::map<std::filesystem::path, std::filesystem::path> downloaded_;
    bool ask_again_ = false;  // for the covers that were missing the last time
    int tab_ = 0;                                         // 0 = all, then the consoles in order
    int home_row_ = 0, recent_focus_ = 0, all_focus_ = 0, grid_focus_ = 0, empty_focus_ = 0;
    std::optional<Game> chosen_;                          // of the options panel
    int option_focus_ = 0;
    std::string query_;
    int key_focus_ = 0, result_focus_ = 0;
    bool in_results_ = false;

    // Game
    std::unique_ptr<GameSession> session_;
    std::optional<Game> loading_;
    int loading_slot_ = -1, loading_frames_ = 0;
    Box launch_box_{}, launch_from_{};
    double played_since_ = 0;
    int pause_focus_ = 0, slot_focus_ = 0;
    bool slots_saving_ = true;

    // Settings
    std::optional<Game> settings_game_;  // its own settings instead of the general ones
    int section_ = 0, row_focus_ = 0;
    bool in_rows_ = false;
    int pad_console_ = 0;
    std::optional<PadButton> assigning_;  // the function waiting for a button
    std::optional<Game> cover_for_;       // the browser looks for an image, not a folder
    std::filesystem::path browse_path_;
    std::vector<std::filesystem::path> drives_;
    std::vector<Entry> entries_;
    int entry_focus_ = 0, drive_focus_ = 0;
    bool in_drives_ = false;
    std::mutex count_mutex_;
    std::map<std::filesystem::path, int> counts_;

    // Last, so that they stop before what they write to goes away.
    std::jthread scanner_, counter_;
    std::unique_ptr<CoverFetcher> covers_;  // none while capturing
};

}  // namespace ezy::frontend
