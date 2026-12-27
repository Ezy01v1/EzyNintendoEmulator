#include "app.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <iostream>
#include <numbers>
#include <system_error>
#include <tuple>
#include <utility>

#include "app_state.hpp"
#include "gc/disc.hpp"

namespace ezy::frontend {

namespace {

constexpr double kBootSeconds = 1.3;
constexpr double kSaveEverySeconds = 60;  // of play, so that a power cut loses little
constexpr float kCard = 880, kCardHeight = 320, kSmall = 200, kGap = 28;  // "Seguir jugando"
constexpr float kRowCover = 236, kRowGap = 32, kRowTop = 610;              // "Todos los juegos"
constexpr float kNarrow = 200;                                            // room for a title under a cover
constexpr float kCellGap = 36, kGridTop = 236, kCaption = 106;
constexpr int kKeyColumns = 8, kLetters = 37, kSpaceKey = 37, kEraseKey = 38;
constexpr std::array<const char*, kLetters> kKeys = {
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "\xC3\x91", "O", "P", "Q", "R",
    "S", "T", "U", "V", "W", "X", "Y", "Z", "0", "1", "2", "3", "4", "5", "6", "7", "8", "9"};

std::int64_t unix_now() { return static_cast<std::int64_t>(std::time(nullptr)); }

PadButton pad_from_sdl(std::uint8_t button) {
    switch (button) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return PadButton::A;
        case SDL_GAMEPAD_BUTTON_EAST: return PadButton::B;
        case SDL_GAMEPAD_BUTTON_WEST: return PadButton::X;
        case SDL_GAMEPAD_BUTTON_NORTH: return PadButton::Y;
        case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return PadButton::Lb;
        case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return PadButton::Rb;
        case SDL_GAMEPAD_BUTTON_BACK: return PadButton::View;
        case SDL_GAMEPAD_BUTTON_START: return PadButton::Menu;
        case SDL_GAMEPAD_BUTTON_DPAD_UP: return PadButton::Up;
        case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return PadButton::Down;
        case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return PadButton::Left;
        case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return PadButton::Right;
        default: return PadButton::Count;
    }
}

PadButton pad_from_key(SDL_Scancode key) {
    switch (key) {
        case SDL_SCANCODE_UP: return PadButton::Up;
        case SDL_SCANCODE_DOWN: return PadButton::Down;
        case SDL_SCANCODE_LEFT: return PadButton::Left;
        case SDL_SCANCODE_RIGHT: return PadButton::Right;
        case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return PadButton::A;
        case SDL_SCANCODE_ESCAPE: case SDL_SCANCODE_BACKSPACE: return PadButton::B;
        case SDL_SCANCODE_X: return PadButton::X;
        case SDL_SCANCODE_Y: return PadButton::Y;
        case SDL_SCANCODE_Q: return PadButton::Lb;
        case SDL_SCANCODE_E: return PadButton::Rb;
        case SDL_SCANCODE_M: return PadButton::Menu;
        default: return PadButton::Count;
    }
}

void step(int& value, int by, int count) { value = std::clamp(value + by, 0, std::max(0, count - 1)); }

std::string games_text(std::size_t count) { return std::to_string(count) + (count == 1 ? " juego" : " juegos"); }

// Where a slot was saved, or 0.
std::int64_t slot_time(const Game& game, int slot) {
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(slot_path(game, slot), ec);
    if (ec) return 0;
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::clock_cast<std::chrono::system_clock>(time).time_since_epoch()).count();
}

int latest_slot(const Game& game) {
    int best = -1;
    std::int64_t best_time = 0;
    for (int i = 0; has_states(game.console) && i < kSlots; ++i) {
        if (const auto time = slot_time(game, i); time > best_time) {
            best = i;
            best_time = time;
        }
    }
    return best;
}

}  // namespace

// ---- Sounds ---------------------------------------------------------------------------------

void MenuSounds::open() {
    const SDL_AudioSpec spec{SDL_AUDIO_F32, 1, 48000};
    stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    if (stream_) SDL_ResumeAudioStreamDevice(stream_);
}

void MenuSounds::play(float from, float to, float seconds) {
    if (!stream_ || volume_ <= 0) return;
    const auto count = static_cast<std::size_t>(seconds * 48000);
    std::vector<float> samples(count);
    double phase = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(count);
        phase += (from + (to - from) * t) / 48000.0;
        const double envelope = std::min(1.0, t * 12) * (1 - t);
        samples[i] = static_cast<float>(std::sin(phase * 2 * std::numbers::pi) * envelope) * volume_ * 0.22F;
    }
    SDL_ClearAudioStream(stream_);  // moving fast does not queue up
    SDL_PutAudioStreamData(stream_, samples.data(), static_cast<int>(count * sizeof(float)));
}

// ---- Loop -----------------------------------------------------------------------------------

App::App(SDL_Window* window, SDL_Renderer* renderer, std::filesystem::path folder)
    : window_(window), renderer_(renderer), folder_(std::move(folder)), ui_(renderer) {
    if (!folder_.empty()) {
        settings_path_ = folder_ / "interface.txt";
        settings_ = load_settings(settings_path_);
        covers_ = std::make_unique<CoverFetcher>(folder_ / "covers");
    }
}

App::~App() {
    close_session();
    for (const auto& [id, pad] : pads_) SDL_CloseGamepad(pad);
}

double App::now() const { return static_cast<double>(SDL_GetTicksNS()) * 1e-9; }

std::string App::clock_text() const {
    if (sample_) return "20:45";
    return date_text(unix_now()).substr(date_text(unix_now()).find(", ") + 2);
}

void App::save() {
    if (!sample_ && !settings_path_.empty()) save_settings(settings_, settings_path_);
}

void App::push(View view) {
    views_.push_back(view);
    nav_.clear();
    ui_.set_animated("enter", 0);
}

void App::pop() {
    if (views_.size() < 2) return;
    if (top() == View::Dialog) dialogs_.pop_back();
    views_.pop_back();
    nav_.clear();
    ui_.set_animated("enter", 1);
}

void App::ask(Dialog dialog) {
    dialogs_.push_back(std::move(dialog));
    push(View::Dialog);
}

void App::toast(std::string text) {
    toast_ = std::move(text);
    toast_until_ = now() + 2.5;
}

void App::set_full_screen(bool on) {
    full_screen_ = on;
    SDL_SetWindowFullscreen(window_, on);
    if (on) SDL_HideCursor();
    else SDL_ShowCursor();
}

void App::apply_sound() {
    sounds_.set_volume(settings_.mute ? 0 : settings_.menu_volume);
    // Loudness is not linear: half the slider should sound like half.
    const float volume = settings_.mute ? 0.0F : static_cast<float>(settings_.game_volume) / 100.0F;
    if (session_) session_->set_gain(volume * volume);
}

void App::run() {
    sounds_.open();
    apply_sound();
    if (settings_.full_screen) set_full_screen(true);
    rescan();
    boot_start_ = now();
    double last_save = now();
    while (running_) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            handle(event);
        }
        take_scan();
        take_covers();
        const bool go = !script_ || script_step();
        for (const Action action : nav_.take(now())) {
            if (!playing()) act(action);
        }
        if (top() == View::Boot && now() - boot_start_ > kBootSeconds) {
            views_.back() = View::Library;
            ui_.set_animated("enter", 0);
        }
        // The loading screen is seen before the game is opened: that takes the thread.
        if (top() == View::Loading && ++loading_frames_ > (settings_.animations ? 18 : 2)) open_session();

        if (playing() && go) {
            session_->wait();
            session_->run();
            update_rumble();
            if (const std::string reason = session_->stop_reason(); !reason.empty()) {
                session_->set_paused(true);
                ask({"El juego se detuvo",
                     "El emulador encontr\xC3\xB3 algo que todav\xC3\xAD" "a no sabe hacer: " + reason.substr(0, 160),
                     {{"Reiniciar juego", [this] { session_->reset(); resume(); }},
                      {"Salir a la biblioteca", [this] { close_session(); }}}});
            }
            if (now() - last_save > kSaveEverySeconds) {
                last_save = now();
                auto& game = edit_record(session_->game());
                game.seconds += static_cast<std::int64_t>(last_save - played_since_);
                played_since_ = last_save;
                save();
            }
        } else {
            SDL_DelayPrecise(15'000'000);
        }
        render(true);
    }
    SDL_HideWindow(window_);  // a download may take a moment to stop
    close_session();
    save();
}

void App::render(bool present) {
    int width = 0, height = 0;
    SDL_GetWindowSize(window_, &width, &height);
    if (width <= 0 || height <= 0 || (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED)) return;
    ui_.prepare(width, height);
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    ui_.begin(std::min(ImGui::GetIO().DeltaTime, 0.05F), settings_.animations && !sample_);
    draw();
    ImGui::Render();
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, 255);
    SDL_RenderClear(renderer_);
    if (session_) session_->lock();
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer_);
    if (present) SDL_RenderPresent(renderer_);
    else SDL_FlushRenderer(renderer_);  // while the game's picture is still ours
    if (session_) session_->unlock();
}

// The pad stops by itself after a moment: ask again while the game keeps its motor on.
void App::update_rumble() {
    constexpr double kAskAgain = 0.2;
    constexpr Uint32 kLastsMs = 400;
    const bool on = settings_.rumble && session_ && session_->rumble();
    if (on == rumbling_ && (!on || now() - rumble_asked_ < kAskAgain)) return;
    rumbling_ = on;
    rumble_asked_ = now();
    for (const auto& [id, pad] : pads_) SDL_RumbleGamepad(pad, on ? 0xC000 : 0, on ? 0x8000 : 0, on ? kLastsMs : 0);
}

void App::handle(const SDL_Event& event) {
    switch (event.type) {
        case SDL_EVENT_QUIT: running_ = false; break;
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: handle_key(event.key); break;
        case SDL_EVENT_GAMEPAD_ADDED:
            if (SDL_Gamepad* pad = SDL_OpenGamepad(event.gdevice.which)) pads_[event.gdevice.which] = pad;
            if (top() == View::Dialog && dialogs_.back().pad_lost) {
                pop();
                resume();
            }
            break;
        case SDL_EVENT_GAMEPAD_REMOVED: {
            const auto it = pads_.find(event.gdevice.which);
            if (it == pads_.end()) break;
            SDL_CloseGamepad(it->second);
            pads_.erase(it);
            nav_.clear();
            chord_.clear();
            stick_x_ = stick_y_ = 0;
            if (playing() && pads_.empty()) {
                session_->set_paused(true);
                ask({.title = "Se desconect\xC3\xB3 el mando",
                     .text = "Pausamos el juego. Vuelve a conectarlo para seguir.",
                     .buttons = {{"Seguir con el teclado", [this] { resume(); }},
                                 {"Salir a la biblioteca", [this] { close_session(); }}},
                     .pad_lost = true});
            }
            break;
        }
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
            pad_button(pad_from_sdl(event.gbutton.button), event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
            const auto axis = static_cast<SDL_GamepadAxis>(event.gaxis.axis);
            if (playing()) {
                session_->pad_axis(axis, event.gaxis.value);
                break;
            }
            const float value = static_cast<float>(event.gaxis.value) / 32767.0F;
            if (axis == SDL_GAMEPAD_AXIS_LEFTX) stick_x_ = value;
            else if (axis == SDL_GAMEPAD_AXIS_LEFTY) stick_y_ = value;
            else break;
            nav_.stick(stick_x_, stick_y_, now());
            break;
        }
        case SDL_EVENT_MOUSE_MOTION:
            if (playing()) {
                int w = 0, h = 0;
                SDL_GetWindowSize(window_, &w, &h);
                const float width = static_cast<float>(w), height = static_cast<float>(h), aspect = session_->aspect();
                const float k = std::min(width / aspect, height);
                if (k > 0) session_->pointer((event.motion.x - (width - k * aspect) / 2) / (k * aspect), (event.motion.y - (height - k) / 2) / k);
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
            if (playing() && (event.button.button == SDL_BUTTON_LEFT || event.button.button == SDL_BUTTON_RIGHT))
                session_->pad_button(event.button.button == SDL_BUTTON_LEFT ? PadButton::A : PadButton::B, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
            break;
        default: break;
    }
}

void App::pad_button(PadButton button, bool down) {
    if (button == PadButton::Count) return;
    const bool chord = chord_.button(button, down);
    if (playing()) {
        if (chord) open_pause();
        else session_->pad_button(button, down);
        return;
    }
    if (assigning_ && down && static_cast<std::size_t>(button) < kAssignable) {
        assign(settings_.buttons[static_cast<std::size_t>(pad_console_)], button, *assigning_);
        assigning_.reset();
        save();
        sounds_.accept();
        return;
    }
    if (!assigning_) nav_.button(button, down, now());
}

void App::handle_key(const SDL_KeyboardEvent& key) {
    if (key.repeat) return;
    if (key.down && key.scancode == SDL_SCANCODE_F11) return set_full_screen(!full_screen_);
    if (playing()) {
        if (key.down && key.scancode == SDL_SCANCODE_ESCAPE) return open_pause();
        if (key.down && key.scancode == SDL_SCANCODE_F5) return session_->reset();
        return session_->key(key.scancode, key.down);
    }
    if (assigning_) {
        if (key.down && key.scancode == SDL_SCANCODE_ESCAPE) assigning_.reset();
        return;
    }
    if (top() == View::Search && key.down) {  // a real keyboard types
        if (key.scancode == SDL_SCANCODE_BACKSPACE) return type("");
        if (key.key == SDLK_SPACE) return type(" ");
        if ((key.key >= SDLK_A && key.key <= SDLK_Z) || (key.key >= SDLK_0 && key.key <= SDLK_9)) {
            const char c = static_cast<char>(key.key);
            return type({&c, 1});
        }
    }
    if (const PadButton button = pad_from_key(key.scancode); button != PadButton::Count) nav_.button(button, key.down, now());
}

void App::act(Action action) {
    switch (top()) {
        case View::Boot: views_.back() = View::Library; break;
        case View::Library: act_library(action); break;
        case View::Search: act_search(action); break;
        case View::Options:
            if (action == Action::Back || action == Action::Options) {
                sounds_.back();
                pop();
            } else {
                act_items(action, option_items(), option_focus_);
            }
            break;
        case View::Pause:
            if (action == Action::Back || action == Action::Settings) {
                sounds_.back();
                resume();
            } else {
                act_items(action, pause_items(), pause_focus_);
            }
            break;
        case View::Slots: act_slots(action); break;
        case View::Settings: act_settings(action); break;
        case View::Browser: act_browser(action); break;
        case View::Dialog: act_dialog(action); break;
        case View::Loading: case View::Game: break;
    }
}

// Up, Down and Accept over the entries of a panel. Entries that cannot be used are skipped.
void App::act_items(Action action, const std::vector<Item>& items, int& focus) {
    const int count = static_cast<int>(items.size());
    if (action == Action::Up || action == Action::Down) {
        const int by = action == Action::Up ? -1 : 1;
        for (int i = focus + by; i >= 0 && i < count; i += by) {
            if (!items[static_cast<std::size_t>(i)].enabled) continue;
            focus = i;
            sounds_.move();
            break;
        }
    }
    if (action == Action::Accept && focus < count && items[static_cast<std::size_t>(focus)].enabled) {
        sounds_.accept();
        items[static_cast<std::size_t>(focus)].action();
    }
}

void App::act_dialog(Action action) {
    Dialog& dialog = dialogs_.back();
    const int before = dialog.focus;
    if (action == Action::Left || action == Action::Up) step(dialog.focus, -1, static_cast<int>(dialog.buttons.size()));
    if (action == Action::Right || action == Action::Down) step(dialog.focus, 1, static_cast<int>(dialog.buttons.size()));
    if (dialog.focus != before) sounds_.move();
    if (action != Action::Accept && action != Action::Back) return;
    const auto chosen = action == Action::Back ? dialog.buttons.back().action : dialog.buttons[static_cast<std::size_t>(dialog.focus)].action;
    if (action == Action::Back) sounds_.back();
    else sounds_.accept();
    pop();
    if (chosen) chosen();
}

// ---- Library --------------------------------------------------------------------------------

void App::rescan() {
    scanning_ = true;
    scanner_ = std::jthread([this, folders = settings_.folders](std::stop_token stop) {
        Scan scan_result;
        std::map<std::filesystem::path, bool> seen;  // a folder inside another gives its games once
        for (const auto& name : folders) {
            const std::filesystem::path folder = from_utf8(name);
            std::error_code ec;
            if (!std::filesystem::is_directory(folder, ec)) {
                scan_result.counts[name] = -1;
                continue;
            }
            auto found = scan(folder, stop);
            scan_result.counts[name] = static_cast<int>(found.size());
            for (Game& game : found) {
                if (seen.emplace(game.path, true).second) scan_result.games.push_back(std::move(game));
            }
        }
        if (stop.stop_requested()) return;
        const std::lock_guard lock(scan_mutex_);
        scan_done_ = std::move(scan_result);
    });
}

void App::take_scan() {
    {
        const std::lock_guard lock(scan_mutex_);
        if (!scan_done_) return;
        scan_ = std::move(*scan_done_);
        scan_done_.reset();
    }
    scanning_ = false;
    refresh_games();
}

void App::refresh_games() {
    games_.clear();
    beside_.clear();
    downloaded_.clear();
    for (const Game& game : scan_.games) {
        if (record(game).hidden) continue;
        games_.push_back(game);
        for (const char* extension : {".png", ".jpg", ".jpeg"}) {
            const auto image = std::filesystem::path(game.path).replace_extension(extension);
            std::error_code ec;
            if (sample_ || !std::filesystem::exists(image, ec)) continue;
            beside_[game.path] = image;
            break;
        }
        std::error_code ec;
        if (const auto file = cover_file(folder_ / "covers", game); covers_ && std::filesystem::exists(file, ec)) downloaded_[game.path] = file;
    }
    std::ranges::sort(games_, [this](const Game& a, const Game& b) {
        const bool x = record(a).favorite, y = record(b).favorite;
        return x != y ? x : std::pair(fold(a.title), a.path) < std::pair(fold(b.title), b.path);
    });
    step(all_focus_, 0, static_cast<int>(games_.size()));
    step(recent_focus_, 0, static_cast<int>(recent_games().size()));
    step(grid_focus_, 0, static_cast<int>(tab_games().size()) + 1);
    look_for_covers();
}

void App::look_for_covers() {
    if (!covers_) return;
    std::vector<Game> missing;
    for (const Game& game : games_) {
        if (!settings_.covers_online) break;
        if (cover_of(game).empty() && (ask_again_ || !cover_known_missing(cover_file(folder_ / "covers", game)))) missing.push_back(game);
    }
    ask_again_ = false;
    covers_->look_for(std::move(missing));
}

void App::take_covers() {
    if (!covers_) return;
    for (const Game& game : covers_->take()) downloaded_[game.path] = cover_file(folder_ / "covers", game);
}

GameRecord App::record(const Game& game) const {
    const auto it = settings_.games.find(to_utf8(game.path));
    return it == settings_.games.end() ? GameRecord{} : it->second;
}

GameRecord& App::edit_record(const Game& game) { return settings_.games[to_utf8(game.path)]; }

std::filesystem::path App::cover_of(const Game& game) const {
    if (const auto it = settings_.games.find(to_utf8(game.path)); it != settings_.games.end() && !it->second.cover.empty())
        return from_utf8(it->second.cover);
    for (const auto* images : {&beside_, &downloaded_}) {
        if (const auto it = images->find(game.path); it != images->end()) return it->second;
    }
    return {};
}

std::filesystem::path App::shot_path(const Game& game) const {
    if (folder_.empty()) return {};
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char c : to_utf8(game.path)) hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
    return folder_ / "pictures" / (std::to_string(hash) + ".png");
}

std::vector<const Game*> App::tab_games() const {
    std::vector<const Game*> out;
    for (const Game& game : games_) {
        if (tab_ == 0 || static_cast<int>(game.console) == tab_ - 1) out.push_back(&game);
    }
    return out;
}

// The last ones played, or the first of the library before any is.
std::vector<const Game*> App::recent_games() const {
    std::vector<std::pair<std::int64_t, const Game*>> played;
    for (const Game& game : games_) {
        if (const auto time = record(game).last_played; time > 0) played.emplace_back(-time, &game);
    }
    std::ranges::stable_sort(played, {}, &std::pair<std::int64_t, const Game*>::first);
    std::vector<const Game*> out;
    for (const auto& [time, game] : played) out.push_back(game);
    if (out.empty()) {
        for (const Game& game : games_) {
            out.push_back(&game);
        }
    }
    if (out.size() > 4) out.resize(4);
    return out;
}

const Game* App::focused_game() const {
    const auto pick = [](const std::vector<const Game*>& games, int focus) {
        return focus >= 0 && focus < static_cast<int>(games.size()) ? games[static_cast<std::size_t>(focus)] : nullptr;
    };
    if (tab_ == 0) return home_row_ == 0 ? pick(recent_games(), recent_focus_) : pick(tab_games(), all_focus_);
    return pick(tab_games(), grid_focus_);
}

// The shape of the console's boxes.
Box App::grid_cell() const {
    switch (static_cast<Console>(tab_ - 1)) {
        case Console::N64: return {0, 0, 354, 254};
        case Console::GameCube: case Console::Wii: return {0, 0, 236, 332};
        default: return {0, 0, 258, 258};
    }
}

int App::grid_columns() const {
    return std::max(1, static_cast<int>((ui_.width() - 2 * Ui::kMargin + kCellGap) / (grid_cell().w + kCellGap)));
}

void App::act_library(Action action) {
    if (settings_.folders.empty()) {
        if (action == Action::Accept) {
            sounds_.accept();
            open_browser();
        } else if (action == Action::Back) {
            ask({"\xC2\xBF" "Cerrar EzyNintendo?", "", {{"Cerrar", [this] { running_ = false; }}, {"Seguir aqu\xC3\xAD", {}}}});
        } else if (action == Action::Settings) {
            open_settings();
        }
        return;
    }
    if (games_.empty() && !scanning_) {
        if (action == Action::Left || action == Action::Right) {
            empty_focus_ = action == Action::Left ? 0 : 1;
            sounds_.move();
        }
        if (action == Action::Accept) {
            sounds_.accept();
            if (empty_focus_ == 0) open_browser();
            else rescan();
        }
        if (action == Action::Settings) open_settings();
        if (action == Action::Back)
            ask({"\xC2\xBF" "Cerrar EzyNintendo?", "", {{"Cerrar", [this] { running_ = false; }}, {"Seguir aqu\xC3\xAD", {}}}});
        return;
    }

    const auto before = std::tuple(home_row_, recent_focus_, all_focus_, grid_focus_);
    const int all = static_cast<int>(tab_games().size()), recents = static_cast<int>(recent_games().size());
    const int columns = grid_columns(), tiles = all + 1;  // the last one adds a folder
    switch (action) {
        case Action::PrevTab: case Action::NextTab:
            tab_ = (tab_ + (action == Action::NextTab ? 1 : kConsoles)) % (kConsoles + 1);
            grid_focus_ = 0;
            ui_.set_animated("grid-scroll", 0);
            sounds_.move();
            return;
        case Action::Left: case Action::Right: {
            const int by = action == Action::Left ? -1 : 1;
            if (tab_ != 0) step(grid_focus_, by, tiles);
            else if (home_row_ == 0) step(recent_focus_, by, recents);
            else step(all_focus_, by, all);
            break;
        }
        case Action::Up:
            if (tab_ == 0) home_row_ = 0;
            else if (grid_focus_ >= columns) grid_focus_ -= columns;
            break;
        case Action::Down:
            if (tab_ == 0) home_row_ = 1;
            else if (grid_focus_ / columns < (tiles - 1) / columns) grid_focus_ = std::min(grid_focus_ + columns, tiles - 1);
            break;
        case Action::Accept:
            if (const Game* game = focused_game()) {
                sounds_.accept();
                play(*game);
            } else if (tab_ != 0) {
                sounds_.accept();
                open_browser();
            }
            return;
        case Action::Options:
            if (const Game* game = focused_game()) {
                sounds_.accept();
                open_options(*game);
            }
            return;
        case Action::Search:
            sounds_.accept();
            query_.clear();
            in_results_ = false;
            key_focus_ = result_focus_ = 0;
            push(View::Search);
            return;
        case Action::Settings:
            sounds_.accept();
            open_settings();
            return;
        case Action::Back:
            sounds_.back();
            if (tab_ != 0) tab_ = 0;
            else ask({"\xC2\xBF" "Cerrar EzyNintendo?", "", {{"Cerrar", [this] { running_ = false; }}, {"Seguir aqu\xC3\xAD", {}}}});
            return;
        case Action::None: return;
    }
    if (before != std::tuple(home_row_, recent_focus_, all_focus_, grid_focus_)) sounds_.move();
}

void App::draw() {
    // From the last view that covers everything.
    std::size_t first = views_.size() - 1;
    const auto covers_all = [](View view) {
        return view != View::Options && view != View::Pause && view != View::Dialog;
    };
    while (first > 0 && !covers_all(views_[first])) --first;
    for (std::size_t i = first; i < views_.size(); ++i) draw_view(views_[i]);
    ui_.set_offset(0, 0);
    ui_.set_alpha(1);
    if (!toast_.empty() && now() < toast_until_) {
        const float w = ui_.text_width(toast_, Type::Strong) + 72;
        const Box box{(ui_.width() - w) / 2, ui_.height() - 160, w, 76};
        ui_.fill(box, colors::kCream, 12);
        ui_.text(box.x + 36, box.y + 19, toast_, Type::Strong, colors::kInk);
    }
}

void App::draw_view(View view) {
    switch (view) {
        case View::Boot: draw_boot(); break;
        case View::Library: draw_library(); break;
        case View::Options: draw_options(); break;
        case View::Search: draw_search(); break;
        case View::Loading: draw_loading(); break;
        case View::Game: draw_game(); break;
        case View::Pause: draw_pause(); break;
        case View::Slots: draw_slots(); break;
        case View::Settings: draw_settings(); break;
        case View::Browser: draw_browser(); break;
        case View::Dialog: draw_dialog(); break;
    }
}

// Near black, with a touch of the console's colour.
void App::draw_background(std::optional<Console> console) {
    const ImU32 target = mix(IM_COL32(15, 10, 9, 255), console ? console_color(*console) : colors::kBrand, console ? 0.09F : 0.03F);
    const auto channel = [&](const char* key, int shift) {
        const float value = ui_.animate(key, static_cast<float>(target >> shift & 0xFF) / 255.0F);
        return static_cast<ImU32>(std::clamp(value, 0.0F, 1.0F) * 255.0F + 0.5F) << shift;
    };
    const ImU32 color = channel("bg-r", IM_COL32_R_SHIFT) | channel("bg-g", IM_COL32_G_SHIFT) | channel("bg-b", IM_COL32_B_SHIFT) | IM_COL32_A_MASK;
    ui_.fill({0, 0, ui_.width(), ui_.height()}, color);
}

void App::draw_library() {
    const Game* game = focused_game();
    draw_background(game ? std::optional(game->console) : tab_ > 0 ? std::optional(static_cast<Console>(tab_ - 1)) : std::nullopt);
    if (settings_.folders.empty()) return draw_no_folder();
    if (games_.empty() && !scanning_) return draw_no_games();
    ui_.top_bar("", !pads_.empty() || sample_, clock_text());
    draw_tabs();
    if (games_.empty()) {
        ui_.text(ui_.width() / 2, 500, "Buscando juegos\xE2\x80\xA6", Type::Title, colors::kDim, Align::Center);
        return;
    }
    if (tab_ == 0) {
        draw_home();
        ui_.hints({{"A", "Jugar"}, {"Y", "Opciones"}, {"X", "Buscar"}, {"Menu", "Ajustes"}});
    } else {
        draw_grid();
        ui_.hints({{"A", "Jugar"}, {"Y", "Opciones"}, {"B", "Volver"}, {"LB", ""}, {"RB", "Consola"}});
    }
}

void App::draw_tabs() {
    std::vector<std::pair<float, float>> places;  // x and width of each pill
    float total = 0;
    for (int i = 0; i <= kConsoles; ++i) {
        const auto name = i == 0 ? std::string_view("Todos") : console_name(static_cast<Console>(i - 1));
        const float w = ui_.text_width(name, Type::Body) + 48;
        places.emplace_back(total, w);
        total += w + 8;
    }
    const float left = (ui_.width() - total) / 2, y = 58;
    const auto& active = places[static_cast<std::size_t>(tab_)];
    ui_.fill({left + ui_.animate("tab-x", active.first), y, ui_.animate("tab-w", active.second), 56}, colors::kBrand, 28);
    for (int i = 0; i <= kConsoles; ++i) {
        const auto& [x, w] = places[static_cast<std::size_t>(i)];
        const bool on = i == tab_;
        const auto name = i == 0 ? std::string_view("Todos") : console_name(static_cast<Console>(i - 1));
        ui_.text(left + x + 24, y + 11, name, Type::Body, on ? colors::kInk : colors::kCream);
    }
    ui_.pad_button(left - 76, y + 28, "LB");
    ui_.pad_button(left + total + 12, y + 28, "RB");
}

Box App::draw_tile(const Game& game, const Box& room, bool focused, std::string_view key) {
    const Box box = ui_.cover_box(game, cover_of(game), room, true);
    const float grow = ui_.animate(key, focused ? 1.0F : 0.0F);
    const Box grown = box.grown(8 * grow);
    ui_.cover(game, cover_of(game), grown);
    ui_.focus_ring(grown, grow);
    if (record(game).favorite) {
        ui_.circle(grown.x + grown.w - 28, grown.y + 28, 19, IM_COL32(15, 10, 9, 220));
        const float cx = grown.x + grown.w - 28, cy = grown.y + 28;
        for (int i = 0; i < 5; ++i) {  // a star out of five triangles
            const auto point = [&](double turn, float r) {
                const double angle = (turn / 5 - 0.25) * 2 * std::numbers::pi;
                return ImVec2{cx + r * static_cast<float>(std::cos(angle)), cy + r * static_cast<float>(std::sin(angle))};
            };
            ui_.quad({cx, cy}, point(i - 0.5, 5.5F), point(i, 13), point(i + 0.5, 5.5F), colors::kCream);
        }
    }
    if (focused) launch_box_ = grown;
    return box;
}

void App::draw_home() {
    const auto recents = recent_games();
    const bool played = !recents.empty() && record(*recents.front()).last_played > 0;
    ui_.text(Ui::kMargin, 150, played ? "Seguir jugando" : "Para empezar", Type::Strong, colors::kCream);
    float x = Ui::kMargin;
    constexpr float kTop = 206;
    // The card gives up some of its width so that the others always fit.
    std::vector<float> slots;
    float others = 0;
    for (const Game* game : recents) slots.push_back(std::max(kNarrow, kSmall * ui_.cover_aspect(*game, cover_of(*game))));
    for (std::size_t i = 0; i < slots.size(); ++i) others += static_cast<int>(i) == recent_focus_ ? 0 : slots[i] + kGap;
    const float widest = std::min(kCard, ui_.width() - 2 * Ui::kMargin - others);
    for (std::size_t i = 0; i < recents.size(); ++i) {
        const Game& game = *recents[i];
        const bool wide = static_cast<int>(i) == recent_focus_, focused = wide && home_row_ == 0;
        const float e = ui_.animate("wide" + std::to_string(i), wide ? 1.0F : 0.0F);
        const float w = slots[i] + (widest - slots[i]) * e, pad = 24 * e, cover = kSmall + (kCardHeight - 48 - kSmall) * e;
        const Box card{x, kTop, w, kSmall + (kCardHeight - kSmall) * e};
        const Box picture{x + pad, kTop + pad, cover * ui_.cover_aspect(game, cover_of(game)), cover};
        ui_.fill(card, faded(colors::kPanel, e), 12);
        ui_.cover(game, cover_of(game), picture);
        ui_.focus_ring(card, focused ? e : 0, 12);
        if (focused) launch_box_ = picture;
        if (e > 0.5F) {
            ui_.set_alpha((e - 0.5F) * 2);
            const float tx = picture.x + picture.w + 40, tw = x + w - tx - 24;
            ui_.chip(tx, kTop + 30, game.console);
            const float used = ui_.paragraph(tx, kTop + 86, tw, game.title, Type::Title, colors::kCream, 2);
            ui_.paragraph(tx, kTop + 92 + used, tw, played_text(record(game), sample_ ? record(game).last_played : unix_now()), Type::Body, colors::kDim, 1);
            if (focused) ui_.button({tx, kTop + 238, 190, 58}, "Jugar", true, "A");
            ui_.set_alpha(1);
        } else {
            ui_.set_alpha(1 - e * 2);
            ui_.circle(x + 7, kTop + kSmall + 33, 7, console_color(game.console));
            ui_.paragraph(x + 24, kTop + kSmall + 16, slots[i] - 24, game.title, Type::Body, colors::kCream, 2);
            ui_.set_alpha(1);
        }
        x += w + kGap;
    }

    const auto all = tab_games();
    ui_.text(Ui::kMargin, 556, "Todos los juegos", Type::Strong, colors::kCream);
    ui_.text(ui_.width() - Ui::kMargin, 558, games_text(all.size()), Type::Body, colors::kFaint, Align::Right);
    std::vector<float> lefts{0};  // one more than games: where the next one would be
    for (const Game* game : all) lefts.push_back(lefts.back() + std::max(kNarrow, kRowCover * ui_.cover_aspect(*game, cover_of(*game))) + kRowGap);
    const float room = ui_.width() - 2 * Ui::kMargin, length = lefts.back() - kRowGap;
    const float wanted = std::clamp(lefts[static_cast<std::size_t>(all_focus_)] - room * 0.55F, 0.0F, std::max(0.0F, length - room));
    const float scroll = ui_.animate("row-scroll", wanted);
    for (std::size_t i = 0; i < all.size(); ++i) {
        const Box box{Ui::kMargin + lefts[i] - scroll, kRowTop, lefts[i + 1] - lefts[i] - kRowGap, kRowCover};
        if (box.x > ui_.width() || box.x + box.w < -20) continue;
        const bool focused = home_row_ == 1 && static_cast<int>(i) == all_focus_;
        draw_tile(*all[i], box, focused, "row" + std::to_string(i));
        ui_.circle(box.x + 7, box.y + box.h + 35, 7, console_color(all[i]->console));
        ui_.paragraph(box.x + 24, box.y + box.h + 18, box.w - 20, all[i]->title, Type::Body, focused ? colors::kCream : colors::kDim, 2);
    }
}

void App::draw_grid() {
    const auto games = tab_games();
    const auto console = static_cast<Console>(tab_ - 1);
    const float title = ui_.text(Ui::kMargin, 146, console_name(console), Type::Title, colors::kCream);
    ui_.text(Ui::kMargin + title + 24, 162, games_text(games.size()), Type::Body, colors::kDim);

    const int columns = grid_columns(), count = static_cast<int>(games.size()) + 1;
    const Box cell = grid_cell();
    const float pitch = cell.h + kCaption;
    const float rows = static_cast<float>((count - 1) / columns + 1), room = ui_.height() - 120 - kGridTop;
    const float row = static_cast<float>(grid_focus_ / columns);
    const float scroll = ui_.animate("grid-scroll", std::clamp(row * pitch - (room - pitch), 0.0F, std::max(0.0F, rows * pitch - room)));
    ui_.clip({0, kGridTop - 24, ui_.width(), room + 24});
    for (int i = 0; i < count; ++i) {
        const Box box{Ui::kMargin + static_cast<float>(i % columns) * (cell.w + kCellGap),
                      kGridTop + static_cast<float>(i / columns) * pitch - scroll, cell.w, cell.h};
        if (box.y > ui_.height() || box.y + pitch < kGridTop - 24) continue;
        const bool focused = i == grid_focus_;
        const std::string key = "grid" + std::to_string(i);
        if (i + 1 < count) {
            const Game& game = *games[static_cast<std::size_t>(i)];
            draw_tile(game, box, focused, key);
            ui_.paragraph(box.x, box.y + box.h + 18, box.w, game.title, Type::Body, focused ? colors::kCream : colors::kDim, 2);
        } else {
            const float grow = ui_.animate(key, focused ? 1.0F : 0.0F);
            const Box grown = box.grown(8 * grow);
            ui_.fill(grown, colors::kPanel);
            ui_.outline(grown, colors::kLine, 3);
            ui_.focus_ring(grown, grow);
            ui_.folder_icon(box.x + box.w / 2 - 38, box.y + box.h / 2 - 55, 76, focused ? colors::kCream : colors::kFaint);
            ui_.text(box.x + box.w / 2, box.y + box.h / 2 + 27, "A\xC3\xB1" "adir carpeta", Type::Body, colors::kDim, Align::Center);
        }
    }
    ui_.unclip();
}

void App::draw_no_folder() {
    ui_.top_bar("", !pads_.empty() || sample_, clock_text());
    const float cx = ui_.width() / 2;
    // Three covers coming out of a folder.
    const std::array<std::pair<Console, float>, 3> covers = {{{Console::GameBoy, -118.0F}, {Console::N64, 0.0F}, {Console::GameCube, 118.0F}}};
    for (std::size_t i = 0; i < covers.size(); ++i) {
        const float lift = i == 1 ? 34.0F : 0.0F;
        ui_.cover({{}, std::string(1, static_cast<char>('b' + i * 3)), covers[i].first}, {}, {cx + covers[i].second - 68, 250 - lift, 136, 136});
    }
    ui_.fill({cx - 214, 318, 170, 50}, IM_COL32(92, 70, 58, 255), 12);
    ui_.fill({cx - 214, 344, 428, 196}, IM_COL32(74, 55, 46, 255), 16);
    ui_.fill({cx - 44, 430, 88, 12}, colors::kFaint, 6);
    ui_.text(cx, 596, "Elige tu carpeta de juegos", Type::Big, colors::kCream, Align::Center);
    ui_.paragraph(cx - 560, 704, 1120, "EzyNintendo busca tus juegos ah\xC3\xAD y en sus subcarpetas. No los mueve ni los cambia.",
                  Type::Strong, colors::kDim, 2, Align::Center);
    ui_.button({cx - 190, 812, 380, 84}, "Elegir carpeta", true, "A");
    ui_.hints({{"A", "Elegir carpeta"}, {"Menu", "Ajustes"}});
}

void App::draw_no_games() {
    ui_.top_bar("", !pads_.empty() || sample_, clock_text());
    const float cx = ui_.width() / 2;
    ui_.text(cx, 220, "No encontr\xC3\xA9 juegos aqu\xC3\xAD", Type::Big, colors::kCream, Align::Center);
    std::string where = "Busqu\xC3\xA9 en ";
    where += settings_.folders.size() == 1 ? settings_.folders.front() : std::to_string(settings_.folders.size()) + " carpetas";
    ui_.paragraph(cx - 700, 330, 1400, where + " y sus subcarpetas. Estos son los archivos que reconozco:", Type::Strong, colors::kDim, 2, Align::Center);
    constexpr std::array<std::pair<Console, std::string_view>, 4> kFormats = {
        {{Console::GameBoy, ".gb  .gbc"}, {Console::Gba, ".gba"}, {Console::N64, ".z64  .v64  .n64"}, {Console::GameCube, ".iso  .gcm  .wbfs"}}};
    for (std::size_t i = 0; i < kFormats.size(); ++i) {
        const Box box{cx - 440 + static_cast<float>(i % 2) * 450, 470 + static_cast<float>(i / 2) * 104, 430, 88};
        ui_.fill(box, colors::kPanel, 10);
        ui_.chip(box.x + 24, box.y + 23, kFormats[i].first);
        ui_.text(box.x + box.w - 24, box.y + 27, kFormats[i].second, Type::Body, colors::kDim, Align::Right);
    }
    ui_.button({cx - 440, 750, 430, 84}, "Elegir otra carpeta", empty_focus_ == 0);
    ui_.button({cx + 10, 750, 430, 84}, "Buscar otra vez", empty_focus_ == 1);
    ui_.focus_ring(empty_focus_ == 0 ? Box{cx - 440, 750, 430, 84} : Box{cx + 10, 750, 430, 84}, 1, 10);
    ui_.hints({{"A", "Elegir"}, {"Menu", "Ajustes"}});
}

// ---- Options of a game ------------------------------------------------------------------------

void App::open_options(const Game& game) {
    chosen_ = game;
    option_focus_ = 0;
    push(View::Options);
}

std::vector<App::Item> App::option_items() {
    const Game game = *chosen_;
    const GameRecord now_ = record(game);
    const int slot = sample_ ? 0 : latest_slot(game);
    std::vector<Item> items;
    items.push_back({"Jugar", [this, game] { pop(); play(game); }, true});
    items.push_back({"Continuar partida guardada", [this, game, slot] { pop(); play(game, slot); }, slot >= 0});
    items.push_back({now_.favorite ? "Quitar de favoritos" : "A\xC3\xB1" "adir a favoritos", [this, game] {
                         auto& entry = edit_record(game);
                         entry.favorite = !entry.favorite;
                         save();
                         refresh_games();
                     }});
    items.push_back({"Cambiar portada", [this, game] { open_browser(game); }});
    items.push_back({"Ajustes de este juego", [this, game] { open_settings(game); }, true});
    items.push_back({"Quitar de la biblioteca", [this, game] {
                         ask({"\xC2\xBFQuitar de la biblioteca?",
                              game.title + " dejar\xC3\xA1 de aparecer. El archivo no se borra; para recuperarlo, a\xC3\xB1" "ade otra vez su carpeta.",
                              {{"Quitar", [this, game] {
                                    edit_record(game).hidden = true;
                                    save();
                                    refresh_games();
                                    pop();
                                }},
                               {"Cancelar", {}}},
                              false, 1});
                     }, true, true});
    return items;
}

void App::draw_items(const std::vector<Item>& items, int focus, const Box& first, std::string_view key) {
    const float target = first.y + static_cast<float>(focus) * (first.h + 10);
    ui_.fill({first.x, ui_.animate(key, target), first.w, first.h}, colors::kBrand, 10);
    for (std::size_t i = 0; i < items.size(); ++i) {
        const Box box{first.x, first.y + static_cast<float>(i) * (first.h + 10), first.w, first.h};
        const bool on = static_cast<int>(i) == focus;
        if (!on) ui_.fill(box, colors::kRow, 10);
        const ImU32 color = on ? colors::kInk : !items[i].enabled ? colors::kFaint : items[i].danger ? colors::kDanger : colors::kCream;
        ui_.text(box.x + 28, box.y + box.h / 2 - 19, items[i].label, Type::Strong, color);
    }
}

void App::draw_options() {
    const float enter = ui_.animate("enter", 1);
    ui_.fill({0, 0, ui_.width(), ui_.height()}, IM_COL32(6, 4, 4, static_cast<int>(170 * enter)));
    constexpr float kWidth = 720;
    ui_.set_offset((1 - enter) * kWidth, 0);
    const float x = ui_.width() - kWidth;
    ui_.fill({x, 0, kWidth, ui_.height()}, colors::kPanel);
    ui_.cover(*chosen_, cover_of(*chosen_), {x + 48, 64, 180, 180});
    ui_.chip(x + 256, 66, chosen_->console);
    const float used = ui_.paragraph(x + 256, 120, kWidth - 304, chosen_->title, Type::Title, colors::kCream, 2);
    const GameRecord entry = record(*chosen_);
    ui_.paragraph(x + 256, 124 + used, kWidth - 304, played_text(entry, sample_ ? entry.last_played : unix_now()), Type::Body, colors::kDim, 2);
    draw_items(option_items(), option_focus_, {x + 48, 322, kWidth - 96, 80}, "option-bar");
    ui_.hints({{"A", "Elegir"}, {"B", "Cerrar"}});
    ui_.set_offset(0, 0);
}

// ---- Search ---------------------------------------------------------------------------------

std::vector<const Game*> App::search_results() const {
    std::vector<const Game*> out;
    if (query_.empty()) return out;
    for (const Game& game : games_) {
        if (matches(game.title, query_)) out.push_back(&game);
    }
    return out;
}

// Nothing to add means to erase the last character.
void App::type(std::string_view character) {
    if (!character.empty()) {
        if (query_.size() < 40) query_ += character;
    } else if (!query_.empty()) {
        while (query_.size() > 1 && (static_cast<unsigned char>(query_.back()) & 0xC0) == 0x80) query_.pop_back();
        query_.pop_back();
    }
    result_focus_ = 0;
    sounds_.move();
}

void App::act_search(Action action) {
    const auto results = search_results();
    const int found = static_cast<int>(results.size());
    if (found == 0) in_results_ = false;
    if (action == Action::Back) {
        sounds_.back();
        if (in_results_) in_results_ = false;
        else pop();
        return;
    }
    if (action == Action::Search) return type("");
    if (action == Action::Options) {
        if (in_results_) open_options(*results[static_cast<std::size_t>(result_focus_)]);
        else in_results_ = found > 0;
        return sounds_.move();
    }
    const int key_before = key_focus_, result_before = result_focus_;
    const bool zone_before = in_results_;
    if (in_results_) {
        constexpr int kColumns = 3;
        if (action == Action::Accept) {
            sounds_.accept();
            const Game game = *results[static_cast<std::size_t>(result_focus_)];
            return play(game);
        }
        if (action == Action::Left && result_focus_ % kColumns == 0) in_results_ = false;
        else if (action == Action::Left) --result_focus_;
        else if (action == Action::Right) step(result_focus_, 1, found);
        else if (action == Action::Up && result_focus_ >= kColumns) result_focus_ -= kColumns;
        else if (action == Action::Down && result_focus_ / kColumns < (found - 1) / kColumns) step(result_focus_, kColumns, found);
    } else {
        const int row = key_focus_ >= kLetters ? 5 : key_focus_ / kKeyColumns;
        const int column = key_focus_ == kSpaceKey ? 0 : key_focus_ == kEraseKey ? 5 : key_focus_ % kKeyColumns;
        if (action == Action::Accept) {
            if (key_focus_ == kSpaceKey) return type(" ");
            return type(key_focus_ == kEraseKey ? "" : kKeys[static_cast<std::size_t>(key_focus_)]);
        }
        if (action == Action::Right) {
            const bool last = key_focus_ == kEraseKey || key_focus_ == kLetters - 1 || (key_focus_ < kLetters && column == kKeyColumns - 1);
            if (last) in_results_ = found > 0;
            else ++key_focus_;
        }
        if (action == Action::Left && column > 0) --key_focus_;
        if (action == Action::Up && row > 0) key_focus_ = std::min((row - 1) * kKeyColumns + column, kLetters - 1);
        if (action == Action::Down && row < 4) key_focus_ = std::min((row + 1) * kKeyColumns + column, kLetters - 1);
        if (action == Action::Down && row == 4) key_focus_ = column < 5 ? kSpaceKey : kEraseKey;
    }
    if (key_before != key_focus_ || result_before != result_focus_ || zone_before != in_results_) sounds_.move();
}

void App::draw_search() {
    const auto results = search_results();
    draw_background(in_results_ && !results.empty() ? std::optional(results[static_cast<std::size_t>(result_focus_)]->console) : std::nullopt);
    ui_.top_bar("Buscar", !pads_.empty() || sample_, clock_text());
    const Box field{Ui::kMargin, 162, 836, 84};
    ui_.fill(field, colors::kRow, 12);
    const float used = ui_.text(field.x + 28, field.y + 14, query_, Type::Title, colors::kCream);
    if (query_.empty()) ui_.text(field.x + 44, field.y + 25, "Escribe el nombre de un juego", Type::Body, colors::kFaint);
    if (sample_ || std::fmod(ui_.time(), 1.0) < 0.6) ui_.fill({field.x + 34 + used, field.y + 18, 4, 48}, colors::kBrand);

    constexpr float kKey = 94, kPitch = 106, kTop = 278;
    const auto key = [&](const Box& box, std::string_view label, bool focused) {
        ui_.fill(box, focused ? colors::kBrand : colors::kRow, 10);
        if (focused) ui_.focus_ring(box, 1, 10);
        ui_.text(box.x + box.w / 2, box.y + box.h / 2 - 19, label, Type::Strong, focused ? colors::kInk : colors::kCream, Align::Center);
    };
    for (int i = 0; i < kLetters; ++i) {
        key({Ui::kMargin + static_cast<float>(i % kKeyColumns) * kPitch, kTop + static_cast<float>(i / kKeyColumns) * kPitch, kKey, kKey},
            kKeys[static_cast<std::size_t>(i)], !in_results_ && key_focus_ == i);
    }
    key({Ui::kMargin, kTop + 5 * kPitch, 5 * kPitch - 12, kKey}, "Espacio", !in_results_ && key_focus_ == kSpaceKey);
    key({Ui::kMargin + 5 * kPitch, kTop + 5 * kPitch, 3 * kPitch - 12, kKey}, "Borrar", !in_results_ && key_focus_ == kEraseKey);

    constexpr float kLeft = 1012, kCover = 248, kResultPitch = 282, kResultRow = 350;
    if (query_.empty()) {
        ui_.paragraph(kLeft, 186, 800, "Los juegos aparecen aqu\xC3\xAD mientras escribes.", Type::Strong, colors::kFaint, 2);
    } else if (results.empty()) {
        ui_.paragraph(kLeft, 186, 800, "Ning\xC3\xBAn juego se llama as\xC3\xAD.", Type::Strong, colors::kDim, 2);
    } else {
        ui_.text(kLeft, 186, std::to_string(results.size()) + (results.size() == 1 ? " resultado" : " resultados"), Type::Strong, colors::kCream);
        const float scroll = ui_.animate("result-scroll", std::max(0.0F, static_cast<float>(result_focus_ / 3 - 1) * kResultRow));
        ui_.clip({kLeft - 24, 246, ui_.width() - kLeft + 24, ui_.height() - 246 - 110});
        for (std::size_t i = 0; i < results.size(); ++i) {
            const Box box{kLeft + static_cast<float>(i % 3) * kResultPitch, 270 + static_cast<float>(i / 3) * kResultRow - scroll, kCover, kCover};
            const bool focused = in_results_ && static_cast<int>(i) == result_focus_;
            draw_tile(*results[i], box, focused, "result" + std::to_string(i));
            ui_.circle(box.x + 7, box.y + box.h + 35, 7, console_color(results[i]->console));
            ui_.paragraph(box.x + 24, box.y + box.h + 18, box.w - 20, results[i]->title, Type::Body, colors::kCream, 2);
        }
        ui_.unclip();
    }
    if (in_results_) ui_.hints({{"A", "Jugar"}, {"Y", "Opciones"}, {"B", "Volver al teclado"}});
    else ui_.hints({{"A", "Escribir"}, {"X", "Borrar"}, {"Y", "Ir a resultados"}, {"B", "Volver"}});
}

// ---- Playing --------------------------------------------------------------------------------

void App::play(const Game& game, int slot) {
    loading_ = game;
    loading_slot_ = slot;
    loading_frames_ = 0;
    launch_from_ = launch_box_.w > 0 ? launch_box_ : Box{ui_.width() / 2 - 100, 400, 200, 200};
    push(View::Loading);
}

void App::open_session() {
    const Game game = *loading_;
    const GameRecord entry = record(game);
    session_ = GameSession::open(game, entry.image.value_or(settings_.image), renderer_, folder_, settings_.rumble);
    if (!session_) {
        pop();
        auto lock = gc::Disc::Lock::None;
        if (game.console == Console::Wii) (void)gc::Disc::open(game.path, &lock);
        if (lock != gc::Disc::Lock::None) {
            ask({lock == gc::Disc::Lock::NoKey ? "Falta la clave de la Wii" : "La clave de la Wii no es correcta",
                 game.title + " est\xC3\xA1 cifrado, como en el disco. Pon la clave com\xC3\xBAn de tu consola en un archivo common-key.bin, en la misma "
                              "carpeta del juego. Las copias en formato NKit no la necesitan.", {{"Entendido", {}}}});
            return;
        }
        ask({"No se pudo abrir el juego", game.title + " est\xC3\xA1 da\xC3\xB1" "ado, incompleto o ya no est\xC3\xA1 en su carpeta.", {{"Entendido", {}}}});
        return;
    }
    session_->set_controls(settings_.buttons[static_cast<std::size_t>(game.console)], settings_.dead_zone);
    apply_sound();
    if (loading_slot_ >= 0 && !session_->load_slot(loading_slot_)) toast("No se pudo cargar la partida guardada");
    edit_record(game).last_played = unix_now();
    save();
    played_since_ = now();
    views_.back() = View::Game;
    nav_.clear();
    ui_.set_animated("launch", 1);
}

void App::close_session() {
    if (!session_) return;
    const Game game = session_->game();
    if (!session_->paused()) edit_record(game).seconds += static_cast<std::int64_t>(now() - played_since_);
    // The last picture, to offer it as a cover.
    if (const auto path = shot_path(game); !path.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        const Picture picture = session_->capture();
        write_png(path, picture.width, picture.height, picture.argb);
        ui_.forget_picture(path);
    }
    session_.reset();
    update_rumble();
    while (views_.size() > 1) pop();
    home_row_ = recent_focus_ = 0;
    save();
}

void App::open_pause() {
    session_->set_paused(true);
    update_rumble();
    edit_record(session_->game()).seconds += static_cast<std::int64_t>(now() - played_since_);
    save();
    pause_focus_ = 0;
    push(View::Pause);
}

// Back to the game from any menu over it.
void App::resume() {
    while (views_.size() > 1 && top() != View::Game) pop();
    if (!session_) return;
    session_->set_controls(settings_.buttons[static_cast<std::size_t>(session_->game().console)], settings_.dead_zone);
    session_->set_paused(false);
    played_since_ = now();
}

std::vector<App::Item> App::pause_items() {
    const Console console = session_ ? session_->game().console : Console::N64;
    const bool states = has_states(console);
    const auto slots = [this](bool saving) {
        slots_saving_ = saving;
        slot_focus_ = 0;
        push(View::Slots);
    };
    return {{"Seguir jugando", [this] { resume(); }},
            {"Guardar partida", [slots] { slots(true); }, states},
            {"Cargar partida", [slots] { slots(false); }, states},
            {"Reiniciar juego", [this] {
                 ask({"\xC2\xBFReiniciar el juego?", "Lo que no hayas guardado se pierde.",
                      {{"Reiniciar", [this] { session_->reset(); resume(); }}, {"Cancelar", {}}}, false, 1});
             }},
            {"Ajustes", [this] { open_settings(); }},
            {"Salir a la biblioteca", [this] {
                 ask({"\xC2\xBFSalir a la biblioteca?", "Lo que no hayas guardado se pierde.",
                      {{"Salir", [this] { close_session(); }}, {"Seguir aqu\xC3\xAD", {}}}, false, 1});
             }, true, true}};
}

void App::act_slots(Action action) {
    const int before = slot_focus_;
    const Game game = session_->game();
    const bool used = slot_time(game, slot_focus_) != 0;
    switch (action) {
        case Action::Left: if (slot_focus_ % 2 == 1) --slot_focus_; break;
        case Action::Right: if (slot_focus_ % 2 == 0) ++slot_focus_; break;
        case Action::Up: if (slot_focus_ >= 2) slot_focus_ -= 2; break;
        case Action::Down: if (slot_focus_ < 2) slot_focus_ += 2; break;
        case Action::PrevTab: slots_saving_ = true; sounds_.move(); break;
        case Action::NextTab: slots_saving_ = false; sounds_.move(); break;
        case Action::Back: sounds_.back(); pop(); return;
        case Action::Search:
            if (!used) return;
            ask({"\xC2\xBF" "Borrar esta partida?", "La partida del hueco " + std::to_string(slot_focus_ + 1) + " se borra para siempre.",
                 {{"Borrar", [this, game, slot = slot_focus_] {
                       std::error_code ec;
                       std::filesystem::remove(slot_path(game, slot), ec);
                       toast(ec ? "No se pudo borrar" : "Partida borrada");
                       std::filesystem::remove(slot_picture_path(game, slot), ec);
                       ui_.forget_picture(slot_picture_path(game, slot));
                   }},
                  {"Cancelar", {}}}, false, 1});
            return;
        case Action::Accept: {
            const auto store = [this, game, slot = slot_focus_] {
                const bool saved = session_->save_slot(slot);
                ui_.forget_picture(slot_picture_path(game, slot));
                toast(saved ? "Partida guardada" : "No se pudo guardar la partida");
            };
            if (slots_saving_ && used) {
                ask({"\xC2\xBFReemplazar esta partida?", "Lo que hab\xC3\xAD" "a en el hueco " + std::to_string(slot_focus_ + 1) + " se pierde.",
                     {{"Reemplazar", store}, {"Cancelar", {}}}});
            } else if (slots_saving_) {
                sounds_.accept();
                store();
            } else if (used) {
                sounds_.accept();
                if (session_->load_slot(slot_focus_)) resume();
                else toast("Esa partida no es de este juego o est\xC3\xA1 da\xC3\xB1" "ada");
            }
            return;
        }
        default: break;
    }
    if (before != slot_focus_) sounds_.move();
}

void App::draw_boot() {
    ui_.fill({0, 0, ui_.width(), ui_.height()}, IM_COL32(15, 10, 9, 255));
    const float t = sample_ || !settings_.animations ? 1.0F : static_cast<float>(std::min((now() - boot_start_) / 0.9, 1.0));
    constexpr float kHeight = 260, kLogoWidth = kHeight * 1487.0F / 694.0F;
    const float x = (ui_.width() - kLogoWidth) / 2, y = (ui_.height() - kHeight) / 2 - 40;
    ui_.logo(x, y, kHeight, t);
    ui_.fill({ui_.width() / 2 - 180, y + kHeight + 72, 360, 6}, colors::kLine, 3);
    ui_.fill({ui_.width() / 2 - 180, y + kHeight + 72, 360 * (sample_ ? 0.6F : t), 6}, colors::kBrand, 3);
}

void App::draw_loading() {
    draw_background(loading_->console);
    const float enter = ui_.animate("enter", 1), cx = ui_.width() / 2;
    ui_.set_alpha(enter);
    ui_.top_bar("", !pads_.empty() || sample_, clock_text());
    ui_.chip(cx - (ui_.text_width(console_name(loading_->console), Type::Body) + 28) / 2, 676, loading_->console);
    const float used = ui_.paragraph(cx - 700, 742, 1400, loading_->title, Type::Big, colors::kCream, 1, Align::Center);
    ui_.text(cx, 752 + used, loading_slot_ >= 0 ? "Cargando tu partida\xE2\x80\xA6" : "Cargando\xE2\x80\xA6", Type::Strong, colors::kDim, Align::Center);
    ui_.set_alpha(1);
    ui_.cover(*loading_, cover_of(*loading_), mix(launch_from_, {cx - 230, 180, 460, 460}, enter));
}

void App::draw_game() {
    const Box all{0, 0, ui_.width(), ui_.height()};
    ui_.fill(all, IM_COL32_BLACK);
    if (sample_) {  // a landscape instead of a game
        ui_.fill(all, IM_COL32(74, 60, 104, 255));
        ui_.circle(1380, 280, 110, IM_COL32(244, 170, 70, 255));
        ui_.triangle({300, 760}, {860, 240}, {1420, 760}, IM_COL32(58, 48, 86, 255));
        ui_.triangle({1000, 760}, {1500, 380}, {2000, 760}, IM_COL32(48, 40, 74, 255));
        ui_.fill({0, 740, ui_.width(), 340}, IM_COL32(56, 110, 74, 255));
        ui_.quad({900, 740}, {1020, 740}, {1420, 1080}, {500, 1080}, IM_COL32(120, 104, 98, 255));
        return;
    }
    if (!session_) return;
    const float aspect = session_->aspect(), k = std::min(all.w / aspect, all.h);
    const Box picture{(all.w - k * aspect) / 2, (all.h - k) / 2, k * aspect, k};
    ui_.image(session_->texture(), picture);
    if (const float launch = ui_.animate("launch", 0); launch > 0.01F && loading_) {  // the cover opens into the game
        ui_.set_alpha(launch);
        ui_.fill(all, IM_COL32_BLACK);
        ui_.cover(*loading_, cover_of(*loading_), mix(Box{(all.w - all.h) / 2, 0, all.h, all.h}, {all.w / 2 - 230, 180, 460, 460}, launch));
        ui_.set_alpha(1);
    }
    if (settings_.show_speed && top() == View::Game) {
        const std::string speed = std::to_string(session_->speed_percent()) + " %";
        ui_.fill({24, 24, ui_.text_width(speed, Type::Body) + 32, 50}, IM_COL32(0, 0, 0, 170), 8);
        ui_.text(40, 32, speed, Type::Body, colors::kCream);
    }
}

void App::draw_pause() {
    const float enter = ui_.animate("enter", 1);
    ui_.fill({0, 0, ui_.width(), ui_.height()}, IM_COL32(6, 4, 4, static_cast<int>(165 * enter)));
    constexpr float kWidth = 680;
    const Game game = session_ ? session_->game() : *loading_;
    ui_.set_offset((enter - 1) * kWidth, 0);
    ui_.fill({0, 0, kWidth, ui_.height()}, colors::kPanel);
    ui_.cover(game, cover_of(game), {Ui::kMargin - 32, 64, 160, 160});
    ui_.text(Ui::kMargin + 156, 66, "En pausa", Type::Body, colors::kDim);
    ui_.paragraph(Ui::kMargin + 156, 106, kWidth - Ui::kMargin - 188, game.title, Type::Title, colors::kCream, 2);
    draw_items(pause_items(), pause_focus_, {Ui::kMargin - 32, 286, kWidth - 2 * Ui::kMargin + 64, 82}, "pause-bar");
    if (!has_states(game.console))
        ui_.paragraph(Ui::kMargin - 32, 852, kWidth - 2 * Ui::kMargin + 64,
                      "En GameCube se guarda dentro del juego, en su tarjeta de memoria.", Type::Body, colors::kDim, 3);
    ui_.set_offset(0, 0);
    ui_.hints({{"A", "Elegir"}, {"B", "Seguir jugando"}});
}

void App::draw_slots() {
    const Game game = session_ ? session_->game() : *loading_;
    draw_background(game.console);
    ui_.top_bar("Partidas guardadas", !pads_.empty() || sample_, clock_text());
    ui_.paragraph(Ui::kMargin, 158, 1000, game.title, Type::Strong, colors::kDim, 1);
    const float x = ui_.width() - Ui::kMargin - 460;
    ui_.pad_button(x - 68, 180, "LB");
    ui_.fill({x + ui_.animate("slot-tab", slots_saving_ ? 0.0F : 200.0F), 152, 190, 56}, colors::kBrand, 28);
    ui_.text(x + 95, 163, "Guardar", Type::Body, slots_saving_ ? colors::kInk : colors::kCream, Align::Center);
    ui_.text(x + 295, 163, "Cargar", Type::Body, slots_saving_ ? colors::kCream : colors::kInk, Align::Center);
    ui_.pad_button(x + 404, 180, "RB");
    const float w = (ui_.width() - 2 * Ui::kMargin - 36) / 2, h = 336;
    bool used_focus = false;
    for (int i = 0; i < kSlots; ++i) {
        const Box box{Ui::kMargin + static_cast<float>(i % 2) * (w + 36), 246 + static_cast<float>(i / 2) * (h + 36), w, h};
        const std::int64_t time = sample_ ? (i < 2 ? 1 : 0) : slot_time(game, i);
        const bool focused = i == slot_focus_;
        if (focused) used_focus = time != 0;
        ui_.fill(box, focused ? colors::kRowFocus : colors::kPanel, 14);
        const Box thumb{box.x + 28, box.y + 28, 373, h - 56};
        ui_.fill(thumb, IM_COL32(15, 10, 9, 255));
        SDL_Texture* picture = time && !sample_ ? ui_.picture(slot_picture_path(game, i)) : nullptr;
        if (picture) {
            float pw = 4, ph = 3;
            SDL_GetTextureSize(picture, &pw, &ph);
            const float k = std::min(thumb.w / pw, thumb.h / ph);
            ui_.image(picture, {thumb.x + (thumb.w - pw * k) / 2, thumb.y + (thumb.h - ph * k) / 2, pw * k, ph * k});
        } else if (time) {
            ui_.cover(game, {}, {thumb.x + (thumb.w - thumb.h) / 2, thumb.y, thumb.h, thumb.h});
        } else {
            ui_.fill({thumb.x + thumb.w / 2 - 30, thumb.y + thumb.h / 2 - 4, 60, 8}, colors::kFaint, 4);
            ui_.fill({thumb.x + thumb.w / 2 - 4, thumb.y + thumb.h / 2 - 30, 8, 60}, colors::kFaint, 4);
        }
        const float tx = thumb.x + thumb.w + 36;
        ui_.text(tx, box.y + 96, "Hueco " + std::to_string(i + 1), Type::Title, time ? colors::kCream : colors::kDim);
        ui_.text(tx, box.y + 166, time ? (sample_ ? std::string("24 dic, 20:45") : date_text(time)) : std::string("Vac\xC3\xADo"), Type::Strong,
                 time ? colors::kDim : colors::kFaint);
        ui_.focus_ring(box, ui_.animate("slot" + std::to_string(i), focused ? 1.0F : 0.0F), 14);
    }
    const std::string_view verb = slots_saving_ ? "Guardar aqu\xC3\xAD" : "Cargar";
    if (used_focus) ui_.hints({{"A", verb}, {"X", "Borrar"}, {"B", "Volver"}});
    else if (slots_saving_) ui_.hints({{"A", verb}, {"B", "Volver"}});
    else ui_.hints({{"B", "Volver"}});
}

void App::draw_dialog() {
    const Dialog& dialog = dialogs_.back();
    const float enter = ui_.animate("enter", 1);
    ui_.fill({0, 0, ui_.width(), ui_.height()}, IM_COL32(6, 4, 4, static_cast<int>(185 * enter)));
    ui_.set_alpha(enter);
    ui_.set_offset(0, (1 - enter) * 40);
    constexpr float kWidth = 1040;
    const float icon = dialog.pad_lost ? 110.0F : 0.0F, h = 330 + icon + (dialog.text.empty() ? 0.0F : 110.0F);
    const Box box{(ui_.width() - kWidth) / 2, (ui_.height() - h) / 2, kWidth, h};
    ui_.fill(box, colors::kPanel, 18);
    ui_.outline(box, colors::kLine, 2, 18);
    const float cx = ui_.width() / 2;
    if (dialog.pad_lost) ui_.pad_icon(cx - 60, box.y + 56, 120, colors::kDanger);
    ui_.text(cx, box.y + 60 + icon, dialog.title, Type::Title, colors::kCream, Align::Center);
    ui_.paragraph(box.x + 70, box.y + 138 + icon, kWidth - 140, dialog.text, Type::Strong, colors::kDim, 3, Align::Center);
    const float count = static_cast<float>(dialog.buttons.size()), w = 420, gap = 28;
    float x = cx - (count * w + (count - 1) * gap) / 2;
    for (std::size_t i = 0; i < dialog.buttons.size(); ++i, x += w + gap) {
        const Box button{x, box.y + h - 134, w, 84};
        ui_.button(button, dialog.buttons[i].label, static_cast<int>(i) == dialog.focus);
    }
    ui_.set_offset(0, 0);
    ui_.set_alpha(1);
}

// ---- Capture --------------------------------------------------------------------------------

// What the window would show now, into a PNG.
bool App::shoot(const std::filesystem::path& file) {
    int width = 0, height = 0;
    SDL_GetWindowSize(window_, &width, &height);
    SDL_Texture* target = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, width, height);
    if (!target) return false;
    SDL_SetRenderTarget(renderer_, target);
    render(false);
    SDL_Surface* read = SDL_RenderReadPixels(renderer_, nullptr);
    SDL_Surface* surface = read ? SDL_ConvertSurface(read, SDL_PIXELFORMAT_ARGB8888) : nullptr;
    SDL_SetRenderTarget(renderer_, nullptr);
    bool good = false;
    if (surface) {
        std::vector<std::uint32_t> pixels(static_cast<std::size_t>(width) * static_cast<std::size_t>(height));
        for (int y = 0; y < height; ++y)
            SDL_memcpy(pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width),
                       static_cast<const std::uint8_t*>(surface->pixels) + y * surface->pitch, static_cast<std::size_t>(width) * 4);
        good = write_png(file, width, height, pixels);
    }
    SDL_DestroySurface(surface);
    SDL_DestroySurface(read);
    SDL_DestroyTexture(target);
    return good;
}

bool App::capture(const std::filesystem::path& folder) {
    sample_ = true;
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    settings_ = {};
    const auto game = [](const char* path, const char* title, Console console) { return Game{path, title, console}; };
    const std::vector<Game> games = {game("E:/Juegos/mk64.z64", "Mario Kart 64", Console::N64),
                                     game("E:/Juegos/sms.iso", "Super Mario Sunshine", Console::GameCube),
                                     game("E:/Juegos/silver.gbc", "Pok\xC3\xA9mon Silver", Console::GameBoy),
                                     game("E:/Juegos/mkdd.iso", "Mario Kart: Double Dash!!", Console::GameCube),
                                     game("E:/Juegos/sm2.iso", "Spider-Man 2", Console::GameCube),
                                     game("E:/Juegos/bmx.iso", "Dave Mirra Freestyle BMX 2", Console::GameCube),
                                     game("E:/Juegos/sm.z64", "Spider-Man", Console::N64),
                                     game("E:/Juegos/minish.gba", "The Minish Cap", Console::Gba)};
    const auto stock = [&] {
        settings_.folders = {"E:/Juegos"};
        scan_ = {games, {{"E:/Juegos", static_cast<int>(games.size())}}};
        for (std::size_t i = 0; i < 4; ++i) settings_.games[to_utf8(games[i].path)] = {.last_played = 1'800'000'000 - static_cast<std::int64_t>(i), .seconds = 4800};
        settings_.games[to_utf8(games[1].path)].favorite = true;
        refresh_games();
    };
    loading_ = games[0];
    bool good = true;
    int number = 0;
    const auto shoot = [&](const char* name, std::vector<View> views, const std::function<void()>& prepare = {}) {
        views_ = std::move(views);
        if (prepare) prepare();
        ++number;
        const std::string file = (number < 10 ? "0" : "") + std::to_string(number) + '-' + name + ".png";
        good = this->shoot(folder / file) && good;
    };
    const auto settings = [&](const char* name, int section) {
        shoot(name, {View::Library, View::Settings}, [&] {
            section_ = section;
            in_rows_ = true;
            row_focus_ = 0;
        });
    };

    stock();
    shoot("arranque", {View::Boot});
    shoot("biblioteca", {View::Library});
    shoot("consola", {View::Library}, [&] { tab_ = 4; });
    tab_ = 0;
    chosen_ = games[0];
    shoot("opciones", {View::Library, View::Options});
    shoot("buscar", {View::Library, View::Search}, [&] {
        query_ = "mar";
        key_focus_ = 18;
    });
    loading_ = games[1];
    shoot("cargando", {View::Library, View::Loading});
    loading_ = games[0];
    shoot("pausa", {View::Library, View::Game, View::Pause});
    shoot("partidas", {View::Library, View::Game, View::Slots});
    settings("ajustes-carpetas", 0);
    settings("ajustes-imagen", 1);
    settings("ajustes-sonido", 2);
    pad_console_ = static_cast<int>(Console::N64);
    settings("ajustes-mando", 3);
    settings("ajustes-general", 4);
    settings_.folders.clear();
    shoot("sin-carpeta", {View::Library});
    shoot("elegir-carpeta", {View::Library, View::Browser}, [&] {
        drives_ = {"C:/", "E:/"};
        drive_focus_ = 1;
        browse_path_ = "E:/Juegos";
        for (const char* name : {"gamecube", "GBA", "N64", "WII"}) entries_.push_back({browse_path_ / name, name, true, {}});
        counts_ = {{browse_path_ / "gamecube", 4}, {browse_path_ / "GBA", 1}, {browse_path_ / "N64", 2}, {browse_path_ / "WII", 0}};
    });
    settings_.folders = {"E:/Juegos"};
    games_.clear();
    shoot("sin-juegos", {View::Library});
    stock();
    dialogs_.push_back({"Se desconect\xC3\xB3 el mando", "Pausamos el juego. Vuelve a conectarlo para seguir.",
                        {{"Seguir con el teclado", {}}, {"Salir a la biblioteca", {}}}, true});
    shoot("aviso", {View::Library, View::Game, View::Dialog});
    views_ = {View::Boot};
    dialogs_.clear();
    return good;
}

// ---- Entry ----------------------------------------------------------------------------------

int run_app(const AppOptions& options) {
    const bool capture = !options.capture.empty();
    const bool script = !options.script.empty();
    if (script) prepare_script();
    else if (!capture) leave_console();
    if (!SDL_Init(capture ? SDL_INIT_VIDEO : SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        std::cerr << "SDL_Init failed: " << SDL_GetError() << '\n';
        return 1;
    }
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    const auto flags = SDL_WINDOW_RESIZABLE | (capture || script ? SDL_WINDOW_HIDDEN : 0);
    if (!SDL_CreateWindowAndRenderer("EzyNintendo", capture ? 1920 : 1280, capture ? 1080 : 720, flags, &window, &renderer)) {
        std::cerr << "SDL_CreateWindowAndRenderer failed: " << SDL_GetError() << '\n';
        SDL_Quit();
        return 1;
    }
    SDL_SetRenderVSync(renderer, 0);  // the games pace themselves (see main.cpp)
    std::filesystem::path folder;
    if (script) {
        folder = options.folder;
    } else if (char* pref = SDL_GetPrefPath("", "ezyemu")) {
        folder = from_utf8(pref);
        SDL_free(pref);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);
    bool good = true;
    {
        App app(window, renderer, capture ? std::filesystem::path{} : folder);
        if (script) app.open_script(options.script);
        if (capture) good = app.capture(options.capture);
        else app.run();
    }
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return good ? 0 : 1;
}

}  // namespace ezy::frontend
