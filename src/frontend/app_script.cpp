// ezyemu --ui-script <orders> <folder>: the interface driven by a virtual pad, for tests.
// The orders are read from a file that may keep growing; with none left, the game waits.
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iostream>
#include <sstream>
#include <utility>

#include "app_state.hpp"

namespace ezy::frontend {

namespace {

struct Control {
    std::string_view name;
    int button = -1, axis = -1;
    std::int16_t value = 0, rest = 0;
};

constexpr std::int16_t kFull = 32767, kBack = -32768;
constexpr std::array<Control, 22> kControls = {{
    {"A", SDL_GAMEPAD_BUTTON_SOUTH}, {"B", SDL_GAMEPAD_BUTTON_EAST}, {"X", SDL_GAMEPAD_BUTTON_WEST}, {"Y", SDL_GAMEPAD_BUTTON_NORTH},
    {"LB", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {"RB", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
    {"View", SDL_GAMEPAD_BUTTON_BACK}, {"Menu", SDL_GAMEPAD_BUTTON_START},
    {"Up", SDL_GAMEPAD_BUTTON_DPAD_UP}, {"Down", SDL_GAMEPAD_BUTTON_DPAD_DOWN},
    {"Left", SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {"Right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    {"LU", -1, SDL_GAMEPAD_AXIS_LEFTY, kBack}, {"LD", -1, SDL_GAMEPAD_AXIS_LEFTY, kFull},
    {"LL", -1, SDL_GAMEPAD_AXIS_LEFTX, kBack}, {"LR", -1, SDL_GAMEPAD_AXIS_LEFTX, kFull},
    {"RU", -1, SDL_GAMEPAD_AXIS_RIGHTY, kBack}, {"RD", -1, SDL_GAMEPAD_AXIS_RIGHTY, kFull},
    {"RL", -1, SDL_GAMEPAD_AXIS_RIGHTX, kBack}, {"RR", -1, SDL_GAMEPAD_AXIS_RIGHTX, kFull},
    {"LT", -1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, kFull, kBack}, {"RT", -1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, kFull, kBack},
}};

void put16(std::ostream& out, std::uint32_t v) { out.put(static_cast<char>(v)).put(static_cast<char>(v >> 8)); }
void put32(std::ostream& out, std::uint32_t v) { put16(out, v & 0xFFFF), put16(out, v >> 16); }

void write_wav(const std::string& path, const std::vector<float>& samples, int rate) {
    std::ofstream out(from_utf8(path), std::ios::binary);
    const auto bytes = static_cast<std::uint32_t>(samples.size() * 2), hz = static_cast<std::uint32_t>(rate);
    out << "RIFF", put32(out, 36 + bytes), out << "WAVEfmt ", put32(out, 16), put16(out, 1), put16(out, 2);
    put32(out, hz), put32(out, hz * 4), put16(out, 4), put16(out, 16), out << "data", put32(out, bytes);
    for (const float s : samples) put16(out, static_cast<std::uint32_t>(static_cast<std::int16_t>(std::clamp(s, -1.0F, 1.0F) * 32767.0F)));
}

}  // namespace

// Before SDL_Init: only the virtual pad, and no sound on the speakers.
void prepare_script() {
    for (const char* hint : {SDL_HINT_XINPUT_ENABLED, SDL_HINT_JOYSTICK_HIDAPI, SDL_HINT_JOYSTICK_RAWINPUT, SDL_HINT_JOYSTICK_WGI,
                             SDL_HINT_JOYSTICK_DIRECTINPUT, SDL_HINT_JOYSTICK_GAMEINPUT})
        SDL_SetHint(hint, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
}

struct App::Script {
    struct Step {
        std::string order, text;
        double ticks = 0;
    };
    std::ifstream file;
    std::string partial;
    std::vector<Step> steps;  // the next one last
    SDL_JoystickID id = 0;
    SDL_Joystick* pad = nullptr;
    bool motor = false;
    // The wait under way
    bool waiting = false;
    double left = 0, started = 0, last = 0;
    std::uint64_t fields = 0, first_field = 0;
    std::vector<float> sound;

    void plug() {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.userdata = this;
        desc.Rumble = [](void* self, Uint16 low, Uint16) {
            auto& script = *static_cast<Script*>(self);
            if ((low != 0) != script.motor) std::cout << "motor " << (low ? "on" : "off") << std::endl;
            script.motor = low != 0;
            return true;
        };
        id = SDL_AttachVirtualJoystick(&desc);
        pad = id ? SDL_OpenJoystick(id) : nullptr;
        if (!pad) std::cout << "no virtual pad: " << SDL_GetError() << '\n';
        else for (const auto& c : kControls) if (c.rest) SDL_SetJoystickVirtualAxis(pad, c.axis, c.rest);
    }
    void unplug() {
        if (pad) SDL_CloseJoystick(pad);
        if (id) SDL_DetachVirtualJoystick(id);
        pad = nullptr;
        id = 0;
    }
    void set(const std::string& names, bool down) {
        std::stringstream list(names);
        for (std::string name; std::getline(list, name, '+');) {
            const auto it = std::ranges::find(kControls, name, &Control::name);
            if (it == kControls.end()) std::cout << "unknown control " << name << '\n';
            else if (it->button >= 0) SDL_SetJoystickVirtualButton(pad, it->button, down);
            else SDL_SetJoystickVirtualAxis(pad, it->axis, down ? it->value : it->rest);
        }
    }
    bool read() {  // a whole line more
        for (;;) {
            const int c = file.get();
            if (c == EOF) {
                file.clear();
                return false;
            }
            if (c == '\n') break;
            if (c != '\r') partial += static_cast<char>(c);
        }
        std::istringstream line(std::exchange(partial, {}));
        std::string order, text;
        line >> order;
        if (order.empty() || order[0] == '#') return true;
        double a = 0, b = 0;
        if (order == "press" || order == "mash") {
            line >> text;
            if (!(line >> a)) a = order == "press" ? 8 : 300;
            if (!(line >> b)) b = 30;
            const int times = order == "press" ? 1 : std::max(1, static_cast<int>(a / b));
            const double hold = order == "press" ? a : 6, gap = order == "press" ? 8 : std::max(1.0, b - 6);
            for (int i = 0; i < times; ++i)
                steps.insert(steps.end(), {{"up-after", {}, gap}, {"up", text}, {"hold", {}, hold}, {"down", text}});
        } else if (order == "wait") {
            line >> a;
            steps.push_back({order, {}, a});
        } else {
            std::getline(line >> std::ws, text);
            steps.push_back({order, text});
        }
        return true;
    }
};

void App::open_script(const std::filesystem::path& orders) {
    script_ = std::shared_ptr<Script>(new Script, [](Script* script) {
        script->unplug();
        delete script;
    });
    script_->file.open(orders, std::ios::binary);
    script_->plug();
}

// True while the game should run.
bool App::script_step() {
    Script& s = *script_;
    const auto ticks = [&] {  // fields of the game or, in the menus, sixtieths of a second
        const std::uint64_t fields = playing() ? session_->fields() : 0;
        const double time = now(), passed = playing() && fields >= s.fields ? static_cast<double>(fields - s.fields) : (time - s.last) * 60;
        s.fields = fields;
        s.last = time;
        return passed;
    };
    if (s.waiting) {
        s.left -= ticks();
        if (s.left > 0 && (!session_ || session_->stop_reason().empty())) return true;
        s.waiting = false;
        if (s.steps.back().order == "wait") {
            const double seconds = now() - s.started;
            std::cout << "waited " << seconds << " s";
            if (playing()) {
                const auto fields = session_->fields() - s.first_field;
                double sum = 0, peak = 0;
                std::size_t quiet = 0;
                for (const float v : s.sound) {
                    sum += static_cast<double>(v) * v;
                    peak = std::max(peak, std::abs(static_cast<double>(v)));
                    quiet += v == 0 ? 1U : 0U;
                }
                const double n = std::max<double>(1, static_cast<double>(s.sound.size()));
                std::cout << ", " << fields << " fields, speed " << static_cast<int>(100 * static_cast<double>(fields) * session_->frame_seconds() / seconds)
                          << " %, sound rms " << std::sqrt(sum / n) << " peak " << peak << " zero " << static_cast<int>(100 * static_cast<double>(quiet) / n) << " %";
            }
            std::cout << std::endl;
        }
        s.steps.pop_back();
    }
    while (!s.steps.empty() || s.read()) {
        if (s.steps.empty()) continue;
        const Script::Step step = s.steps.back();
        if (step.ticks > 0) {
            s.waiting = true;
            s.left = step.ticks;
            s.started = s.last = now();
            s.fields = s.first_field = playing() ? session_->fields() : 0;
            if (step.order == "wait") {
                s.sound.clear();
                if (session_) session_->set_tap(&s.sound);
            }
            return true;
        }
        s.steps.pop_back();
        if (step.order == "down" || step.order == "up") {
            if (s.pad) s.set(step.text, step.order == "down");
        } else if (step.order == "plug") {
            s.plug();
        } else if (step.order == "unplug") {
            s.unplug();
        } else if (step.order == "focus") {  // the first game whose title holds this
            const auto all = tab_games();
            const auto it = std::ranges::find_if(all, [&](const Game* game) { return matches(game->title, step.text); });
            if (it == all.end()) std::cout << "no game " << step.text << std::endl;
            home_row_ = 1;
            all_focus_ = it == all.end() ? 0 : static_cast<int>(it - all.begin());
        } else if (step.order == "shot") {
            std::cout << (shoot(from_utf8(step.text)) ? "shot " : "NO shot ") << step.text << std::endl;
        } else if (step.order == "wav") {  // what the last wait heard
            if (session_) write_wav(step.text, s.sound, session_->sample_rate());
        } else if (step.order == "state") {
            static constexpr std::array<const char*, 11> kViews = {"Boot", "Library", "Options", "Search", "Loading", "Game",
                                                                  "Pause", "Slots", "Settings", "Browser", "Dialog"};
            std::cout << "view " << kViews[static_cast<std::size_t>(top())] << ", games " << games_.size() << ", tab " << tab_;
            if (session_) std::cout << ", playing " << session_->game().title << ", stop [" << session_->stop_reason() << ']';
            if (!dialogs_.empty()) std::cout << ", dialog [" << dialogs_.back().title << ": " << dialogs_.back().text << ']';
            if (now() < toast_until_) std::cout << ", toast [" << toast_ << ']';
            std::cout << std::endl;
        } else if (step.order == "echo") {
            std::cout << step.text << std::endl;
        } else if (step.order == "quit") {
            running_ = false;
            return true;
        } else {
            std::cout << "unknown order " << step.order << std::endl;
        }
    }
    return false;
}

}  // namespace ezy::frontend
