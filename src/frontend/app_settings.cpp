// The settings, a game's own settings and the folder browser.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <shellapi.h>

#include <algorithm>
#include <system_error>
#include <utility>

#include "app_state.hpp"
#include "gc/disc.hpp"
#include "gc/gx/texture_pack.hpp"

namespace ezy::frontend {

namespace {

constexpr std::array<std::string_view, 5> kSections = {"Carpetas", "Imagen", "Sonido", "Mando", "General"};
constexpr float kRowsTop = 162, kRowHeight = 96, kAssignHeight = 66, kRowGap = 12;

void step(int& value, int by, int count) { value = std::clamp(value + by, 0, std::max(0, count - 1)); }

std::string games_text(int count) {
    if (count < 0) return "No encontrada";
    return std::to_string(count) + (count == 1 ? " juego" : " juegos");
}

// What each button of the pad does in a console before any change: its mapping in the
// console's System. Empty where it does nothing.
std::string_view function_name(Console console, PadButton target) {
    using Names = std::array<std::string_view, kAssignable>;  // A, B, X, Y, LB, RB, View, Menu
    static constexpr Names kGameBoy = {"A", "B", "B (otro)", "", "", "", "Select", "Start"};
    static constexpr Names kGba = {"A", "B", "B (otro)", "", "L", "R", "Select", "Start"};
    static constexpr Names kN64 = {"A", "C abajo", "B", "C izquierda", "L", "R", "", "Start"};
    // Held sideways, or with a Nunchuk: see WiiInput.
    static constexpr Names kWii = {"A (o 2)", "B (o agitar)", "Agitar (o 1)", "C (o A)", "C (o A)", "Agitar", "\xE2\x88\x92", "+"};
    static constexpr Names kGameCube = {"A", "B", "X", "Y", "", "Z", "", "Start"};
    const auto i = static_cast<std::size_t>(target);
    switch (console) {
        case Console::GameBoy: return kGameBoy[i];
        case Console::Gba: return kGba[i];
        case Console::N64: return kN64[i];
        case Console::Wii: return kWii[i];
        default: return kGameCube[i];
    }
}

// The compiler's "Dec 24 2026" as "24/12/2026".
std::string build_date() {
    constexpr std::string_view kDate = __DATE__, kMonths = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const std::size_t month = kMonths.find(kDate.substr(0, 3)) / 3 + 1;
    std::string day(kDate.substr(4, 2));
    if (day.front() == ' ') day.erase(0, 1);
    return day + '/' + std::to_string(month) + '/' + std::string(kDate.substr(7));
}

bool is_image(const std::filesystem::path& path) {
    const std::string extension = fold(to_utf8(path.extension()));
    return extension == ".png" || extension == ".jpg" || extension == ".jpeg" || extension == ".bmp";
}

bool inside(const std::string& path, const std::string& folder) {
    if (!path.starts_with(folder)) return false;
    return folder.ends_with('/') || folder.ends_with('\\') || path.size() == folder.size() || path[folder.size()] == '/' ||
           path[folder.size()] == '\\';
}

}  // namespace

void leave_console() {
    DWORD process = 0;
    if (GetConsoleProcessList(&process, 1) == 1) FreeConsole();
}

// ---- Settings -------------------------------------------------------------------------------

void App::open_settings(std::optional<Game> game) {
    settings_game_ = std::move(game);
    in_rows_ = settings_game_.has_value();
    row_focus_ = 0;
    assigning_.reset();
    push(View::Settings);
}

void App::image_rows(std::vector<Row>& out, ImageSettings image, std::optional<Console> only,
                     const std::function<void(const ImageSettings&)>& set) {
    const auto toggle = [&](Console console, const char* label, const char* help, bool ImageSettings::* field) {
        if (only && *only != console && !(console == Console::GameCube && plays_discs(*only))) return;
        out.push_back({.label = label, .help = help, .kind = Row::Kind::Switch,
                       .change = [image, field, set](int) mutable { image.*field = !(image.*field); set(image); },
                       .on = image.*field});
    };
    if (!only || plays_discs(*only)) {
        out.push_back({.label = "Nitidez de GameCube y Wii", .help = "M\xC3\xA1s n\xC3\xADtido pide m\xC3\xA1s a la tarjeta gr\xC3\xA1" "fica",
                       .kind = Row::Kind::Choice,
                       .change = [image, set](int by) mutable {
                           image.gc_scale = by == 0 ? image.gc_scale % 4 + 1 : std::clamp(image.gc_scale + by, 1, 4);
                           set(image);
                       },
                       .choice = image.gc_scale - 1, .choices = {"1x", "2x", "3x", "4x"}});
    }
    toggle(Console::GameCube, "Texturas m\xC3\xA1s n\xC3\xADtidas", "GameCube y Wii: suelos y paredes claros a lo lejos", &ImageSettings::gc_anisotropic);
    toggle(Console::GameCube, "Texturas HD", "GameCube y Wii: usa los paquetes de su carpeta, si hay para el juego", &ImageSettings::gc_textures);
    if (!only || *only == Console::Wii) {
        out.push_back({.label = "Mando de Wii", .help = "Autom\xC3\xA1tico tambi\xC3\xA9n detecta el celular, menos en los juegos con Nunchuk", .kind = Row::Kind::Choice,
                       .change = [image, set](int by) mutable {
                           image.wii_pad = by == 0 ? (image.wii_pad + 1) % 5 : std::clamp(image.wii_pad + by, 0, 4);
                           set(image);
                       },
                       .choice = image.wii_pad, .choices = {"Autom\xC3\xA1tico", "De lado", "Con Nunchuk", "De GameCube", "Celular"}});
    }
    toggle(Console::Wii, "Pantalla ancha de Wii", "Los juegos llenan el televisor, si lo permiten", &ImageSettings::wii_wide);
    toggle(Console::N64, "Filtro suave de N64", "Suaviza los bordes, como la consola real", &ImageSettings::n64_filter);
    toggle(Console::N64, "Modo r\xC3\xA1pido de N64", "En pruebas: acelera algunos juegos, como Mario Kart 64", &ImageSettings::n64_fast);
    toggle(Console::GameBoy, "Colores reales de GB y GBC", "Los tonos suaves de la pantalla original", &ImageSettings::gb_colors);
}

// Opens the folder where the texture packs go: the game's own, or the one with all of them.
App::Row App::textures_row(const std::optional<Game>& game) {
    return {.label = "Abrir la carpeta de texturas HD",
            .help = game ? "Descomprime ah\xC3\xAD un paquete de texturas hecho para Dolphin"
                         : "Dentro, una carpeta por juego con su c\xC3\xB3" "digo, como GK2E52",
            .change = [this, game](int by) {
                if (by != 0) return;
                auto folder = folder_ / "textures";
                if (game) {
                    const auto disc = gc::Disc::open(game->path);
                    if (!disc) return;
                    const auto own = gc::gx::TexturePack::folder_of(folder, disc->game_id());
                    folder = own.empty() ? folder / disc->game_id() : own;
                }
                std::error_code ec;
                std::filesystem::create_directories(folder, ec);
                ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }};
}

std::vector<App::Row> App::rows() {
    using Kind = Row::Kind;
    std::vector<Row> out;
    const auto saved = [this](auto change) {
        return [this, change](int by) {
            change(by);
            save();
            apply_sound();
        };
    };
    if (settings_game_) {
        const Game game = *settings_game_;
        const GameRecord entry = record(game);
        if (game.console == Console::Gba) {
            out.push_back({.label = "Nada que ajustar", .help = "Los juegos de GBA no tienen ajustes de imagen", .kind = Kind::Info, .enabled = false});
            return out;
        }
        out.push_back({.label = "Usar ajustes propios", .help = "Si est\xC3\xA1 apagado, usa los de Ajustes > Imagen", .kind = Kind::Switch,
                       .change = saved([this, game](int) {
                           auto& own = edit_record(game).image;
                           if (own) own.reset();
                           else own = settings_.image;
                       }),
                       .on = entry.image.has_value()});
        const std::size_t first = out.size();
        image_rows(out, entry.image.value_or(settings_.image), game.console, [this, game](const ImageSettings& image) {
            edit_record(game).image = image;
            save();
        });
        for (std::size_t i = first; i < out.size(); ++i) out[i].enabled = entry.image.has_value();
        if (plays_discs(game.console) && !folder_.empty()) out.push_back(textures_row(game));
        return out;
    }
    const auto percent = [&](const char* label, const char* help, int Settings::* field, int max) {
        out.push_back({.label = label, .help = help, .kind = Kind::Slider,
                       .change = saved([this, field, max](int by) { settings_.*field = std::clamp(settings_.*field + by * 5, 0, max); }),
                       .value = settings_.*field, .max = max});
    };
    const auto toggle = [&](const char* label, const char* help, bool Settings::* field) {
        out.push_back({.label = label, .help = help, .kind = Kind::Switch,
                       .change = saved([this, field](int) { settings_.*field = !(settings_.*field); }), .on = settings_.*field});
    };
    switch (section_) {
        case 0:
            for (const std::string& folder : settings_.folders) {
                const auto count = scan_.counts.find(folder);
                const auto name = from_utf8(folder).filename();
                out.push_back({.label = name.empty() ? folder : to_utf8(name), .help = folder,
                               .change = [this, folder](int by) {
                                   if (by != 0) return;
                                   ask({"\xC2\xBFQuitar esta carpeta?", "Sus juegos dejan de aparecer. No se borra ning\xC3\xBAn archivo.",
                                        {{"Quitar", [this, folder] {
                                              std::erase(settings_.folders, folder);
                                              save();
                                              rescan();
                                              row_focus_ = 0;
                                          }},
                                         {"Cancelar", {}}},
                                        false, 1});
                               },
                               .text = count == scan_.counts.end() ? std::string("Buscando\xE2\x80\xA6") : games_text(count->second)});
            }
            out.push_back({.label = "A\xC3\xB1" "adir carpeta", .help = "Tambi\xC3\xA9n se busca en sus subcarpetas",
                           .change = [this](int by) { if (by == 0) open_browser(); }, .text = "+"});
            out.push_back({.label = "Buscar juegos nuevos ahora", .help = "\xC3\x9Asalo despu\xC3\xA9s de copiar juegos a tus carpetas",
                           .change = [this](int by) {
                               if (by != 0) return;
                               ask_again_ = true;
                               rescan();
                           },
                           .enabled = !settings_.folders.empty(), .text = scanning_ ? "Buscando\xE2\x80\xA6" : ""});
            break;
        case 1:
            out.push_back({.label = "Pantalla completa", .help = "Ocupa todo el televisor, sin bordes", .kind = Kind::Switch,
                           .change = [this](int) { set_full_screen(!full_screen_); }, .on = full_screen_ || sample_});
            image_rows(out, settings_.image, std::nullopt, [this](const ImageSettings& image) {
                settings_.image = image;
                save();
            });
            if (!folder_.empty()) out.push_back(textures_row(std::nullopt));
            break;
        case 2:
            percent("Volumen del juego", "M\xC3\xBAsica y efectos de los juegos", &Settings::game_volume, 100);
            percent("Volumen de los men\xC3\xBAs", "Los sonidos al moverte por EzyNintendo", &Settings::menu_volume, 100);
            toggle("Silencio", "Apaga todo el sonido", &Settings::mute);
            break;
        case 3: {
            const auto console = static_cast<Console>(pad_console_);
            out.push_back({.label = "Consola", .help = "Izquierda: su bot\xC3\xB3n. Derecha: el de tu mando", .kind = Kind::Choice,
                           .change = [this](int by) {
                               pad_console_ = by == 0 ? (pad_console_ + 1) % kConsoles : std::clamp(pad_console_ + by, 0, kConsoles - 1);
                           },
                           .choice = pad_console_, .choices = {"GB / GBC", "GBA", "N64", "GameCube", "Wii"}});
            const ButtonMap& map = settings_.buttons[static_cast<std::size_t>(pad_console_)];
            for (std::size_t target = 0; target < kAssignable; ++target) {
                const auto function = static_cast<PadButton>(target);
                const auto name = function_name(console, function);
                if (name.empty()) continue;
                const auto physical = static_cast<PadButton>(std::ranges::find(map, function) - map.begin());
                out.push_back({.label = std::string(name), .kind = Kind::Assign,
                               .change = [this, function](int by) { if (by == 0) assigning_ = function; },
                               .on = assigning_ == function, .text = std::string(button_name(physical))});
            }
            toggle("Vibraci\xC3\xB3n", "En los juegos que la usan. En N64, desde que abres el juego", &Settings::rumble);
            percent("Zona muerta", "S\xC3\xBA" "bela si el personaje se mueve solo", &Settings::dead_zone, 50);
            out.push_back({.label = "Restaurar controles", .help = "Vuelve a los botones de siempre en esta consola",
                           .change = [this](int by) {
                               if (by != 0) return;
                               settings_.buttons[static_cast<std::size_t>(pad_console_)] = kDefaultButtons;
                               settings_.dead_zone = Settings{}.dead_zone;
                               save();
                               toast("Controles restaurados");
                           }});
            break;
        }
        default:
            toggle("Animaciones", "Movimiento suave de portadas y paneles", &Settings::animations);
            toggle("Mostrar velocidad", "Un porcentaje en la esquina mientras juegas; 100 % es la velocidad real", &Settings::show_speed);
            out.push_back({.label = "Buscar portadas en internet", .help = "Descarga la car\xC3\xA1tula de cada juego una sola vez", .kind = Kind::Switch,
                           .change = saved([this](int) {
                               settings_.covers_online = !settings_.covers_online;
                               look_for_covers();
                           }),
                           .on = settings_.covers_online});
            toggle("Abrir en pantalla completa", "Al abrir EzyNintendo", &Settings::full_screen);
            out.push_back({.label = "Acerca de EzyNintendo", .help = "Emulador de GB, GBC, GBA, N64, GameCube y Wii", .kind = Kind::Info,
                           .enabled = false, .text = build_date()});
            break;
    }
    return out;
}

void App::act_settings(Action action) {
    if (assigning_) return;  // waiting for the new button
    const auto list = rows();
    const int count = static_cast<int>(list.size());
    step(row_focus_, 0, count);
    const auto first_enabled = [&] {
        row_focus_ = 0;
        while (row_focus_ + 1 < count && !list[static_cast<std::size_t>(row_focus_)].enabled) ++row_focus_;
    };
    const auto section = [&](int by) {
        const int before = section_;
        step(section_, by, static_cast<int>(kSections.size()));
        if (before == section_) return;
        row_focus_ = 0;
        ui_.set_animated("settings-scroll", 0);
        sounds_.move();
    };
    if (action == Action::Back) {
        sounds_.back();
        if (in_rows_ && !settings_game_) in_rows_ = false;
        else pop();
        return;
    }
    if (!settings_game_ && (action == Action::PrevTab || action == Action::NextTab)) return section(action == Action::PrevTab ? -1 : 1);
    if (!in_rows_) {
        if (action == Action::Up || action == Action::Down) section(action == Action::Up ? -1 : 1);
        if (action == Action::Right || action == Action::Accept) {
            in_rows_ = true;
            first_enabled();
            sounds_.accept();
        }
        return;
    }
    const Row& row = list[static_cast<std::size_t>(row_focus_)];
    const bool adjusts = row.kind == Row::Kind::Slider || row.kind == Row::Kind::Choice;
    if (action == Action::Up || action == Action::Down) {
        const int by = action == Action::Up ? -1 : 1;
        for (int i = row_focus_ + by; i >= 0 && i < count; i += by) {
            if (!list[static_cast<std::size_t>(i)].enabled) continue;
            row_focus_ = i;
            return sounds_.move();
        }
        return;
    }
    if (action == Action::Left && !adjusts && !settings_game_) {
        in_rows_ = false;
        return sounds_.move();
    }
    if (!row.enabled || !row.change) return;
    if (adjusts && (action == Action::Left || action == Action::Right)) {
        row.change(action == Action::Left ? -1 : 1);
        sounds_.move();
    } else if (action == Action::Accept && row.kind != Row::Kind::Slider) {
        row.change(0);
        sounds_.accept();
    }
}

void App::draw_row(const Row& row, const Box& box, bool focused) {
    const float cy = box.y + box.h / 2, right = box.x + box.w - 30;
    ui_.fill(box, focused ? colors::kRowFocus : colors::kPanel, 12);
    if (focused) ui_.outline(box, colors::kBrand, 4, 12);
    const ImU32 color = row.enabled ? colors::kCream : colors::kFaint;
    if (row.help.empty()) {
        ui_.text(box.x + 30, cy - 19, row.label, Type::Strong, color);
    } else {
        ui_.text(box.x + 30, cy - 38, row.label, Type::Strong, color);
        ui_.paragraph(box.x + 30, cy + 3, box.w - 60 - (row.kind == Row::Kind::Choice ? 560.0F : 390.0F), row.help, Type::Body,
                      row.enabled ? colors::kDim : colors::kFaint, 1);
    }
    switch (row.kind) {
        case Row::Kind::Switch: {
            const float t = ui_.animate("switch-" + row.label, row.on ? 1.0F : 0.0F);
            const Box track{right - 84, cy - 22, 84, 44};
            ui_.fill(track, row.enabled ? mix(colors::kLine, colors::kBrand, t) : colors::kLine, 22);
            ui_.circle(track.x + 22 + 40 * t, cy, 16, row.enabled ? colors::kCream : colors::kFaint);
            ui_.text(track.x - 20, cy - 17, row.on ? "S\xC3\xAD" : "No", Type::Body, row.enabled ? colors::kDim : colors::kFaint, Align::Right);
            break;
        }
        case Row::Kind::Slider: {
            const float t = static_cast<float>(row.value) / static_cast<float>(row.max);
            const Box track{right - 340, cy - 5, 230, 10};
            ui_.fill(track, colors::kLine, 5);
            ui_.fill({track.x, track.y, track.w * t, track.h}, colors::kBrand, 5);
            ui_.circle(track.x + track.w * t, cy, 15, colors::kCream);
            ui_.text(right, cy - 17, std::to_string(row.value) + " %", Type::Body, colors::kCream, Align::Right);
            break;
        }
        case Row::Kind::Choice: {
            float total = 0;
            for (const auto& choice : row.choices) total += ui_.text_width(choice, Type::Body) + 36;
            float x = right - total;
            for (std::size_t i = 0; i < row.choices.size(); ++i) {
                const float w = ui_.text_width(row.choices[i], Type::Body) + 36;
                const bool on = static_cast<int>(i) == row.choice;
                if (on) ui_.fill({x, cy - 26, w, 52}, row.enabled ? colors::kBrand : colors::kLine, 8);
                ui_.text(x + 18, cy - 17, row.choices[i], Type::Body, on && row.enabled ? colors::kInk : row.enabled ? colors::kDim : colors::kFaint);
                x += w;
            }
            break;
        }
        case Row::Kind::Assign:
            if (row.on) {
                ui_.text(right, cy - 17, "Pulsa el bot\xC3\xB3n nuevo\xE2\x80\xA6", Type::Body, colors::kBrand, Align::Right);
            } else {
                const float w = row.text.size() == 1 ? 44.0F : ui_.text_width(row.text, Type::Body) + 22;
                ui_.pad_button(right - w, cy, row.text, 44);
            }
            break;
        case Row::Kind::Button: case Row::Kind::Info:
            ui_.text(right, cy - 17, row.text, Type::Body, row.enabled ? colors::kDim : colors::kFaint, Align::Right);
            break;
    }
}

void App::draw_settings() {
    draw_background(settings_game_ ? std::optional(settings_game_->console) : std::nullopt);
    ui_.top_bar(settings_game_ ? "Ajustes de este juego" : "Ajustes", !pads_.empty() || sample_, clock_text());
    float left = Ui::kMargin;
    if (settings_game_) {
        ui_.cover(*settings_game_, cover_of(*settings_game_), {left, kRowsTop, 330, 330});
        ui_.paragraph(left, kRowsTop + 354, 330, settings_game_->title, Type::Strong, colors::kCream, 3);
    } else {
        constexpr float kHeight = 74, kPitch = 86;
        ui_.fill({left, kRowsTop + ui_.animate("section-bar", static_cast<float>(section_) * kPitch), 330, kHeight},
                 in_rows_ ? colors::kRowFocus : colors::kBrand, 12);
        for (std::size_t i = 0; i < kSections.size(); ++i) {
            const bool on = static_cast<int>(i) == section_;
            ui_.text(left + 28, kRowsTop + static_cast<float>(i) * kPitch + 18, kSections[i], Type::Strong,
                     on ? (in_rows_ ? colors::kBrand : colors::kInk) : colors::kDim);
        }
        if (section_ == 3) ui_.pad_icon(left + 45, 690, 240, colors::kLine);
    }
    left += 330 + 44;

    const auto list = rows();
    const float width = ui_.width() - left - Ui::kMargin, room = ui_.height() - 110 - kRowsTop;
    const auto height = [](const Row& row) { return row.kind == Row::Kind::Assign ? kAssignHeight : kRowHeight; };
    float total = 0, focus_top = 0, focus_height = 0;
    for (std::size_t i = 0; i < list.size(); ++i) {
        if (static_cast<int>(i) == row_focus_) {
            focus_top = total;
            focus_height = height(list[i]);
        }
        total += height(list[i]) + kRowGap;
    }
    const float wanted = in_rows_ ? std::clamp(focus_top + focus_height / 2 - room / 2, 0.0F, std::max(0.0F, total - room)) : 0.0F;
    float y = kRowsTop - ui_.animate("settings-scroll", wanted);
    ui_.clip({left - 6, kRowsTop - 6, width + 12, room + 6});
    for (std::size_t i = 0; i < list.size(); ++i) {
        const Box box{left, y, width, height(list[i])};
        if (box.y < ui_.height() && box.y + box.h > 0) draw_row(list[i], box, in_rows_ && static_cast<int>(i) == row_focus_);
        y += box.h + kRowGap;
    }
    ui_.unclip();
    if (settings_game_ || section_ == 1)
        ui_.text(Ui::kMargin, ui_.height() - 79, "La imagen cambia al volver a abrir el juego.", Type::Body, colors::kFaint);
    if (in_rows_) ui_.hints({{"A", "Cambiar"}, {"B", "Volver"}});
    else ui_.hints({{"A", "Entrar"}, {"B", "Volver"}});
}

// ---- Folder browser ---------------------------------------------------------------------------

void App::open_browser(std::optional<Game> cover_for) {
    cover_for_ = std::move(cover_for);
    drives_.clear();
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask >> i & 1)) continue;
        const std::wstring root = {static_cast<wchar_t>(L'A' + i), L':', L'\\'};
        const UINT type = GetDriveTypeW(root.c_str());
        if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_REMOTE) drives_.emplace_back(root);
    }
    std::filesystem::path start;
    if (cover_for_) start = cover_for_->path.parent_path();
    else if (!settings_.folders.empty()) start = from_utf8(settings_.folders.back()).parent_path();
    std::error_code ec;
    if (start.empty() || !std::filesystem::is_directory(start, ec)) start = drives_.empty() ? std::filesystem::path("C:\\") : drives_.back();
    in_drives_ = false;
    browse(start);
    push(View::Browser);
}

void App::browse(const std::filesystem::path& path) {
    browse_path_ = path;
    entry_focus_ = 0;
    entries_.clear();
    for (std::size_t i = 0; i < drives_.size(); ++i) {
        if (drives_[i].root_name() == path.root_name()) drive_focus_ = static_cast<int>(i);
    }
    if (cover_for_) {
        const Game game = *cover_for_;
        std::error_code ec;
        const auto use = [this, game](std::string cover) {
            ui_.forget_picture(cover_of(game));
            edit_record(game).cover = std::move(cover);
            save();
            pop();
        };
        // A copy: the game's last picture changes every time it is played.
        if (const auto shot = shot_path(game); !shot.empty() && std::filesystem::exists(shot, ec)) {
            entries_.push_back({{}, "Usar la \xC3\xBAltima imagen del juego", false, [use, shot] {
                                    auto copy = shot;
                                    copy.replace_extension(".cover.png");
                                    std::error_code error;
                                    std::filesystem::copy_file(shot, copy, std::filesystem::copy_options::overwrite_existing, error);
                                    if (!error) use(to_utf8(copy));
                                }});
        }
        if (!record(game).cover.empty()) entries_.push_back({{}, "Quitar la portada elegida", false, [use] { use(""); }});
    }
    std::vector<Entry> folders, images;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(path, std::filesystem::directory_options::skip_permission_denied, ec), end; !ec && it != end;
         it.increment(ec)) {
        const DWORD attributes = GetFileAttributesW(it->path().c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || attributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
        const bool folder = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (folder) folders.push_back({it->path(), to_utf8(it->path().filename()), true, {}});
        else if (cover_for_ && is_image(it->path())) images.push_back({it->path(), to_utf8(it->path().filename()), false, {}});
    }
    const auto by_name = [](const Entry& entry) { return fold(entry.label); };
    std::ranges::sort(folders, {}, by_name);
    std::ranges::sort(images, {}, by_name);
    for (auto* list : {&folders, &images}) entries_.insert(entries_.end(), std::make_move_iterator(list->begin()), std::make_move_iterator(list->end()));

    counter_ = {};  // stops and waits for the one before
    counts_.clear();
    if (cover_for_) return;
    std::vector<std::filesystem::path> to_count;
    for (const Entry& entry : entries_) to_count.push_back(entry.path);
    counter_ = std::jthread([this, to_count = std::move(to_count)](std::stop_token stop) {
        for (const auto& folder : to_count) {
            // A second each: a folder with a whole disk under it would keep the others waiting.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            auto count = static_cast<int>(scan(folder, stop, deadline).size());
            if (stop.stop_requested()) return;
            if (count == 0 && std::chrono::steady_clock::now() >= deadline) count = -1;  // not known
            const std::lock_guard lock(count_mutex_);
            counts_[folder] = count;
        }
    });
}

void App::use_folder(const std::filesystem::path& path) {
    counter_ = {};
    const std::string folder = to_utf8(path);
    if (std::ranges::find(settings_.folders, folder) == settings_.folders.end()) settings_.folders.push_back(folder);
    // Adding a folder brings back the games that were taken off the library.
    for (auto& [game, entry] : settings_.games) {
        if (inside(game, folder)) entry.hidden = false;
    }
    save();
    rescan();
    pop();
}

void App::act_browser(Action action) {
    const int count = static_cast<int>(entries_.size());
    const int before = in_drives_ ? drive_focus_ : entry_focus_;
    switch (action) {
        case Action::Up: case Action::Down: {
            const int by = action == Action::Up ? -1 : 1;
            if (in_drives_) step(drive_focus_, by, static_cast<int>(drives_.size()));
            else step(entry_focus_, by, count);
            break;
        }
        case Action::Left: case Action::Right:
            if (in_drives_ == (action == Action::Left)) return;
            in_drives_ = action == Action::Left;
            return sounds_.move();
        case Action::Accept:
            if (in_drives_ && !drives_.empty()) {
                sounds_.accept();
                in_drives_ = false;
                browse(std::filesystem::path(drives_[static_cast<std::size_t>(drive_focus_)]));
            } else if (entry_focus_ < count) {
                sounds_.accept();
                const Entry entry = entries_[static_cast<std::size_t>(entry_focus_)];
                if (entry.action) {
                    entry.action();
                } else if (entry.folder) {
                    browse(entry.path);
                } else {
                    const Game game = *cover_for_;
                    edit_record(game).cover = to_utf8(entry.path);
                    save();
                    pop();
                }
            }
            return;
        case Action::Search:
            if (cover_for_) return;
            sounds_.accept();
            return use_folder(browse_path_);
        case Action::Back: {
            sounds_.back();
            const std::filesystem::path from = browse_path_, parent = from.parent_path();
            if (parent.empty() || parent == from) {
                counter_ = {};
                return pop();
            }
            browse(parent);
            for (std::size_t i = 0; i < entries_.size(); ++i) {
                if (entries_[i].path == from) entry_focus_ = static_cast<int>(i);
            }
            return;
        }
        case Action::Options:  // out, without going up level by level
            sounds_.back();
            counter_ = {};
            return pop();
        default: return;
    }
    if (before != (in_drives_ ? drive_focus_ : entry_focus_)) sounds_.move();
}

void App::draw_browser() {
    draw_background(cover_for_ ? std::optional(cover_for_->console) : std::nullopt);
    ui_.top_bar(cover_for_ ? "Cambiar portada" : "Elegir carpeta", !pads_.empty() || sample_, clock_text());
    ui_.paragraph(Ui::kMargin + 374, 162, ui_.width() - 2 * Ui::kMargin - 374, to_utf8(browse_path_), Type::Strong, colors::kDim, 1);
    for (std::size_t i = 0; i < drives_.size(); ++i) {
        const Box box{Ui::kMargin, 222 + static_cast<float>(i) * 86, 330, 74};
        const bool on = static_cast<int>(i) == drive_focus_, focused = on && in_drives_;
        ui_.fill(box, focused ? colors::kBrand : on ? colors::kRowFocus : colors::kPanel, 12);
        ui_.text(box.x + 28, box.y + 18, "Disco " + to_utf8(drives_[i].root_name()), Type::Strong,
                 focused ? colors::kInk : on ? colors::kCream : colors::kDim);
    }
    constexpr float kTop = 222, kHeight = 80, kPitch = 90;
    const float left = Ui::kMargin + 374, width = ui_.width() - left - Ui::kMargin, room = ui_.height() - 120 - kTop;
    if (entries_.empty())
        ui_.text(left, kTop + 20, cover_for_ ? "No hay im\xC3\xA1genes ni carpetas aqu\xC3\xAD" : "No hay m\xC3\xA1s carpetas aqu\xC3\xAD", Type::Strong, colors::kFaint);
    const float total = static_cast<float>(entries_.size()) * kPitch;
    const float wanted = std::clamp(static_cast<float>(entry_focus_) * kPitch - room / 2 + kHeight / 2, 0.0F, std::max(0.0F, total - room));
    const float scroll = ui_.animate("browser-scroll", wanted);
    ui_.clip({left - 6, kTop - 6, width + 12, room + 6});
    const std::lock_guard lock(count_mutex_);
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        const Entry& entry = entries_[i];
        const Box box{left, kTop + static_cast<float>(i) * kPitch - scroll, width, kHeight};
        if (box.y > ui_.height() || box.y + box.h < 0) continue;
        const bool focused = !in_drives_ && static_cast<int>(i) == entry_focus_;
        ui_.fill(box, focused ? colors::kRowFocus : colors::kPanel, 12);
        if (focused) ui_.outline(box, colors::kBrand, 4, 12);
        if (entry.folder) ui_.folder_icon(box.x + 28, box.y + 24, 42, focused ? colors::kCream : colors::kFaint);
        if (!entry.folder && !entry.action) {
            if (focused) {  // only the one looked at: a folder of photos would be slow
                if (SDL_Texture* picture = ui_.picture(entry.path)) ui_.image(picture, {box.x + 22, box.y + 12, 56, 56});
            } else {
                ui_.outline({box.x + 26, box.y + 20, 46, 40}, colors::kFaint, 3, 4);
            }
        }
        ui_.paragraph(box.x + (entry.action ? 28.0F : 96.0F), box.y + 21, width - 330, entry.label, Type::Strong, colors::kCream, 1);
        if (cover_for_ || !entry.folder) continue;
        const auto count = counts_.find(entry.path);
        ui_.text(box.x + box.w - 30, box.y + 23, count == counts_.end() ? std::string("\xE2\x80\xA6") : count->second < 0 ? std::string() : games_text(count->second), Type::Body,
                 count != counts_.end() && count->second > 0 ? colors::kCream : colors::kFaint, Align::Right);
    }
    ui_.unclip();
    if (cover_for_) ui_.hints({{"A", "Elegir"}, {"B", "Subir un nivel"}, {"Y", "Cancelar"}});
    else ui_.hints({{"A", "Abrir"}, {"X", "Usar esta carpeta"}, {"B", "Subir un nivel"}, {"Y", "Cancelar"}});
}

}  // namespace ezy::frontend
