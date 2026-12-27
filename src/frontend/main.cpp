#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app.hpp"
#include "audio_out.hpp"
#include "beeper.hpp"
#include "chip8_system.hpp"
#include "debugger.hpp"
#include "field_log.hpp"
#include "gamecube_system.hpp"
#include "gameboy_system.hpp"
#include "gba_system.hpp"
#include "gpu_screen.hpp"
#include "host_priority.hpp"
#include "n64_system.hpp"
#include "system.hpp"

namespace {

using ezy::frontend::RunState;
using ezy::frontend::System;

constexpr int kWindowWidth = 1280;
constexpr int kWindowHeight = 720;
constexpr double kMaxCatchUpSeconds = 0.25;  // avoid a "spiral of death" after a stall
constexpr int kMaxFramesPerRender = 2;

std::optional<std::vector<std::uint8_t>> read_file(const char* path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file), {});
}

// The file --gc-shader-cache names, or the default one; empty if there is to be none.
std::filesystem::path shader_cache_path(const std::string& option) {
    if (option == "off") return {};
    if (!option.empty()) return option;
    char* folder = SDL_GetPrefPath("", "ezyemu");
    if (!folder) return {};
    // SDL's paths are UTF-8.
    const std::string utf8 = std::string(folder) + "gc-shaders.bin";
    SDL_free(folder);
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

struct Options {
    ezy::frontend::GameBoySettings gb;
    bool n64_gfx_hle = false;
    std::optional<bool> cpu_jit;  // on unless chosen
    bool gc_idle_skip = true;
    bool threaded_gx = true;
    bool async_copies = true;
    bool gc_anisotropic = true;
    std::optional<int> gc_scale;  // unless chosen, 3 with async_copies, which it needs, and 1 without
    unsigned warmup = 0, benchmark = 0;
    std::string gc_field_log;
    std::string gc_shader_cache;  // empty: the user's folder; "off": none
    std::string gc_card;          // empty: beside the disc; "off": none
    bool n64_vi_raw = false;
    bool full_screen = false;
};

// Options after the ROM path. Game Boy: --model auto|dmg|cgb, --boot-rom <file>,
// --no-color-correction. N64: --gfx-hle, --vi-raw. N64/GameCube: --[no-]cpu-jit. GameCube: the --gc
// ones, whose fast paths are on by default, each with a --no-gc to turn it off.
std::optional<Options> parse_options(int argc, char* argv[]) {
    Options options;
    auto& settings = options.gb;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--gfx-hle") {
            options.n64_gfx_hle = true;
        } else if (arg == "--cpu-jit" || arg == "--no-cpu-jit") {
            options.cpu_jit = arg == "--cpu-jit";
        } else if (arg == "--gc-shader-cache" && i + 1 < argc) {
            options.gc_shader_cache = argv[++i];
        } else if (arg == "--gc-card" && i + 1 < argc) {
            options.gc_card = argv[++i];
        } else if (arg == "--gc-field-log" && i + 1 < argc) {
            options.gc_field_log = argv[++i];
        } else if (arg == "--gc-benchmark" && i + 2 < argc) {
            const auto number = [](const std::string& text, unsigned& value) {
                const auto* end = text.data() + text.size();
                const auto parsed = std::from_chars(text.data(), end, value);
                return parsed.ec == std::errc{} && parsed.ptr == end;
            };
            if (!number(argv[++i], options.warmup) || !number(argv[++i], options.benchmark) || !options.benchmark) {
                std::cerr << "Expected --gc-benchmark <warmup fields> <measured fields>\n";
                return std::nullopt;
            }
        } else if (arg == "--gc-anisotropic" || arg == "--no-gc-anisotropic") {
            options.gc_anisotropic = arg == "--gc-anisotropic";
        } else if (arg == "--gc-scale" && i + 1 < argc) {
            const std::string scale = argv[++i];
            if (scale.size() != 1 || scale[0] < '1' || scale[0] > '4') {
                std::cerr << "Expected --gc-scale 1 to 4\n";
                return std::nullopt;
            }
            options.gc_scale = scale[0] - '0';
        } else if (arg == "--gc-async-copies" || arg == "--no-gc-async-copies") {
            options.async_copies = arg == "--gc-async-copies";
        } else if (arg == "--gc-dual-core" || arg == "--no-gc-dual-core") {
            options.threaded_gx = arg == "--gc-dual-core";
        } else if (arg == "--gc-idle-skip" || arg == "--no-gc-idle-skip") {
            options.gc_idle_skip = arg == "--gc-idle-skip";
        } else if (arg == "--full-screen") {
            options.full_screen = true;
        } else if (arg == "--vi-raw") {
            options.n64_vi_raw = true;
        } else if (arg == "--model" && i + 1 < argc) {
            const std::string model = argv[++i];
            if (model == "auto") {
                settings.model = ezy::gb::ModelChoice::Auto;
            } else if (model == "dmg") {
                settings.model = ezy::gb::ModelChoice::Dmg;
            } else if (model == "cgb") {
                settings.model = ezy::gb::ModelChoice::Cgb;
            } else {
                std::cerr << "Unknown model: " << model << " (use auto, dmg or cgb)\n";
                return std::nullopt;
            }
        } else if (arg == "--boot-rom" && i + 1 < argc) {
            settings.boot_rom = read_file(argv[++i]);
            if (!settings.boot_rom) {
                std::cerr << "Could not read boot ROM: " << argv[i] << '\n';
                return std::nullopt;
            }
        } else if (arg == "--no-color-correction") {
            settings.color_correction = false;
        } else {
            std::cerr << "Unknown option: " << arg << '\n';
            return std::nullopt;
        }
    }
    // The larger picture never goes through the console's memory.
    if (options.gc_scale.value_or(1) > 1) options.async_copies = true;
    if (!options.gc_scale) options.gc_scale = options.async_copies ? 3 : 1;
    return options;
}

// The file's extension, lower case: it picks the console.
std::string lower_extension(const char* path) {
    std::string ext = std::filesystem::path(path).extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

// GameCube discs (1.4 GB) are opened by path and read on demand, never loaded into memory.
bool is_disc_image(const std::string& ext) { return ext == ".iso" || ext == ".gcm" || ext == ".wbfs"; }

// Picks the console from the file extension (cartridge ROMs, read whole into `rom`).
std::unique_ptr<System> create_system(const char* path, std::span<const std::uint8_t> rom, Options options) {
    const std::string ext = lower_extension(path);
    if (ext == ".gba") {
        return ezy::frontend::GbaSystem::create(rom, {}, std::filesystem::path(path).replace_extension(".sav"));
    }
    if (ext == ".z64" || ext == ".v64" || ext == ".n64") {
        return ezy::frontend::N64System::create(rom, std::filesystem::path(path), options.n64_gfx_hle,
                                                 options.cpu_jit.value_or(true), options.n64_vi_raw);
    }
    if (ext == ".gb" || ext == ".gbc") {
        return ezy::frontend::GameBoySystem::create(rom, std::filesystem::path(path).replace_extension(".sav"),
                                                    std::move(options.gb));
    }
    return ezy::frontend::Chip8System::create(rom);
}

// Debugger shortcuts. Returns false when the app should quit.
bool handle_shortcut(SDL_Scancode scancode, RunState& run) {
    switch (scancode) {
        case SDL_SCANCODE_ESCAPE:  // out of full screen first
            if (!run.full_screen) return false;
            run.full_screen = false;
            break;
        case SDL_SCANCODE_P: run.paused = !run.paused; break;
        case SDL_SCANCODE_N: run.step_instruction = run.paused; break;
        case SDL_SCANCODE_F5: run.reset = true; break;
        case SDL_SCANCODE_F11: run.full_screen = !run.full_screen; break;
        default: break;
    }
    return true;
}

}  // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) return ezy::frontend::run_app({});
    if (argc == 3 && std::string_view(argv[1]) == "--ui-capture") return ezy::frontend::run_app({.capture = argv[2]});
    if (argc == 4 && std::string_view(argv[1]) == "--ui-script") return ezy::frontend::run_app({.script = argv[2], .folder = argv[3]});
    if (std::string_view(argv[1]) == "--help") {
        std::cerr << "Usage: ezyemu                 open the library\n"
                     "       ezyemu --ui-capture <folder>  draw every screen of the interface into it\n"
                     "       ezyemu --ui-script <orders> <folder>  test the interface with a virtual pad\n"
                     "       ezyemu <rom.ch8 | rom.gb | rom.gbc | rom.gba | rom.z64/.v64/.n64 | disc.iso/.gcm> [options]\n"
                     "  --model auto|dmg|cgb    Game Boy hardware to emulate (auto = Game Boy Color)\n"
                     "  --boot-rom <file>       run a real CGB boot ROM dump (2304 bytes)\n"
                     "  --no-color-correction   show raw CGB colours\n"
                     "  --gfx-hle               N64: run F3DEX 0.95 graphics in C++ (experimental)\n"
                     "  --[no-]cpu-jit          N64/GameCube: translate the CPU's code (default on)\n"
                     "  --[no-]gc-anisotropic   GameCube: use 8x anisotropic filtering on linear textures (default on)\n"
                     "  --[no-]gc-async-copies  GameCube: keep EFB copies on the GPU until the game reads them (default on)\n"
                     "  --gc-scale N            GameCube: draw with N times (1 to 4) the console's resolution (default 3);\n"
                     "                          more than 1 includes --gc-async-copies\n"
                     "  --[no-]gc-dual-core     GameCube: run the graphics commands, vertices and drawing on their own\n"
                     "                          threads (default on)\n"
                     "  --gc-benchmark N M       GameCube: time M field presentations after N warmup fields, then exit\n"
                     "  --gc-shader-cache <file|off>  GameCube: where compiled shaders are kept between runs\n"
                     "                          (default: gc-shaders.bin in the user's ezyemu folder)\n"
                     "  --gc-card <file|off>    GameCube: the memory card in slot A (default: <disc>.card.raw beside\n"
                     "                          the disc; none with --gc-benchmark)\n"
                     "  --gc-field-log <file>    GameCube: with --gc-benchmark, write where each field's time went as CSV\n"
                     "  --[no-]gc-idle-skip     GameCube: skip validated polling loops (default on)\n"
                     "  --full-screen           start with only the picture, as large as it fits (F11)\n"
                     "  --vi-raw                N64: show the raw framebuffer instead of the VI's filtered\n"
                     "                          output (antialias, divot, gamma at 640x480)\n";
        return 1;
    }

    auto options = parse_options(argc, argv);
    if (!options) return 1;
    std::unique_ptr<System> system;
    const bool gamecube = is_disc_image(lower_extension(argv[1]));
    if (!options->gc_field_log.empty() && !options->benchmark) {
        std::cerr << "--gc-field-log requires --gc-benchmark\n";
        return 1;
    }
    if (options->benchmark && !gamecube) {
        std::cerr << "--gc-benchmark requires a GameCube disc\n";
        return 1;
    }
    if (gamecube) {
        std::filesystem::path card;
        if (options->gc_card.empty() && !options->benchmark) card = ezy::gc::CardFile::beside(argv[1]);
        else if (options->gc_card != "off") card = options->gc_card;
        if (options->threaded_gx) ezy::frontend::raise_process_priority();
        system = ezy::frontend::GameCubeSystem::create(argv[1], options->cpu_jit.value_or(true), options->gc_idle_skip, options->threaded_gx,
                                                        options->gc_anisotropic, options->async_copies, shader_cache_path(options->gc_shader_cache), *options->gc_scale, card);
    } else if (const auto rom = read_file(argv[1])) {
        system = create_system(argv[1], *rom, std::move(*options));
    }
    if (!system) {
        std::cerr << "Could not load ROM: " << argv[1] << '\n';
        return 1;
    }

    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        std::cerr << "SDL_Init failed: " << SDL_GetError() << '\n';
        return 1;
    }

    const std::string title = "EzyEmulator - " + std::string(system->name());
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    if (!SDL_CreateWindowAndRenderer(title.c_str(), kWindowWidth, kWindowHeight, SDL_WINDOW_RESIZABLE, &window,
                                     &renderer)) {
        std::cerr << "SDL_CreateWindowAndRenderer failed: " << SDL_GetError() << '\n';
        SDL_Quit();
        return 1;
    }
    // No vsync: a present that waits for the next refresh would round every slow frame up
    // to two refreshes (a 21 ms N64 frame became 33 ms, 30 fps). The loop paces itself.
    SDL_SetRenderVSync(renderer, 0);

    SDL_Texture* texture = nullptr;
    int texture_width = 0, texture_height = 0;
    const bool filtered = gamecube && options->gc_anisotropic;
    std::optional<ezy::frontend::GpuScreen> gpu_screen;
    if (filtered) gpu_screen.emplace(renderer);
    bool video_error = false;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
    ImGui_ImplSDLRenderer3_Init(renderer);
    bool benchmark_complete = !options->benchmark;

    {
        ezy::frontend::Beeper beeper;
        ezy::frontend::AudioOut audio;
        const bool own_audio = system->audio_sample_rate() > 0;
        if (!(own_audio ? audio.open(system->audio_sample_rate()) : beeper.open())) {
            std::cerr << "Audio unavailable, continuing without sound: " << SDL_GetError() << '\n';
        }

        RunState run;
        run.full_screen = options->full_screen;
        std::vector<std::uint32_t> pixels(
            static_cast<std::size_t>(system->screen_width() * system->screen_height()));

        // Fixed-timestep loop: emulation advances in exact frame-sized steps, no matter how
        // often we render (60 Hz, 144 Hz or an uncapped loop).
        const double frame_seconds = system->frame_seconds();
        const double counter_freq = static_cast<double>(SDL_GetPerformanceFrequency());
        std::uint64_t previous = SDL_GetPerformanceCounter();
        double accumulator = 0.0;
        int emulated_frames = 0;
        std::uint64_t fps_window_start = previous;

        std::uint64_t presented = 0, start = previous, last_present = previous;
        std::vector<double> field_ms;
        std::vector<std::uint32_t> prior_image;
        int prior_width = 0, prior_height = 0;
        std::uint64_t prior_picture = 0;  // SharedPicture::id, 0 for one read by the CPU
        std::uint64_t changed = 0, last_change = previous;
        double longest_gap_ms = 0;
        std::size_t changes_on_time = 0;
        std::optional<ezy::frontend::FieldLog> field_log;
        if (!options->gc_field_log.empty())
            field_log.emplace(options->gc_field_log, static_cast<ezy::frontend::GameCubeSystem&>(*system).machine());
        using Step = ezy::frontend::FieldLog;
        const auto mark = [&](Step::Step step) { if (field_log) field_log->mark(step); };
        bool running = true, is_full_screen = false;
        while (running) {
            bool advanced = false;
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                ImGui_ImplSDL3_ProcessEvent(&event);
                if (event.type == SDL_EVENT_QUIT) {
                    running = false;
                } else if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) {
                    if (ImGui::GetIO().WantTextInput) continue;  // typing into a UI field
                    const bool down = event.type == SDL_EVENT_KEY_DOWN;
                    if (down && !event.key.repeat && !handle_shortcut(event.key.scancode, run)) {
                        running = false;
                    }
                    system->handle_key(event.key.scancode, down);
                } else if (event.type == SDL_EVENT_GAMEPAD_ADDED) {
                    // Opened gamepads stay open until SDL_Quit; SDL closes them then.
                    if (SDL_Gamepad* pad = SDL_OpenGamepad(event.gdevice.which)) {
                        std::cerr << "Gamepad connected: " << SDL_GetGamepadName(pad) << '\n';
                    }
                } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event.type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
                    system->handle_gamepad_button(static_cast<SDL_GamepadButton>(event.gbutton.button),
                                                  event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
                } else if (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
                    system->handle_gamepad_axis(static_cast<SDL_GamepadAxis>(event.gaxis.axis), event.gaxis.value);
                }
            }

            // Sleep until the next emulated frame is due instead of spinning (the RDP thread
            // and the OS need the cores); render only when a new frame was emulated.
            const double waited = static_cast<double>(SDL_GetPerformanceCounter() - previous) / counter_freq;
            if (run.paused) {
                SDL_DelayPrecise(static_cast<std::uint64_t>(frame_seconds * 1e9));  // keep the UI at ~60 Hz
            } else if (accumulator + waited < frame_seconds) {
                const auto spare = [&] {
                    const double since = static_cast<double>(SDL_GetPerformanceCounter() - previous) / counter_freq;
                    return std::max(0.0, frame_seconds - accumulator - since);
                };
                system->use_spare_time(std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                                                              std::chrono::duration<double>(spare() - 0.0005)));
                SDL_DelayPrecise(static_cast<std::uint64_t>(spare() * 1e9));
            }
            const std::uint64_t now = SDL_GetPerformanceCounter();
            accumulator += static_cast<double>(now - previous) / counter_freq;
            accumulator = std::min(accumulator, kMaxCatchUpSeconds);
            previous = now;

            if (run.full_screen != is_full_screen) {
                is_full_screen = run.full_screen;
                SDL_SetWindowFullscreen(window, is_full_screen);
                if (is_full_screen) SDL_HideCursor();
                else SDL_ShowCursor();
            }
            if (run.reset) {
                system->reset();
                run.reset = false;
                // The new machine's pictures may get the handles of the old one's.
                if (gpu_screen) gpu_screen.emplace(renderer);
            }

            if (run.paused) {
                if (run.step_instruction) system->step_instruction();
                if (run.step_frame) system->run_frame();
                run.step_instruction = run.step_frame = false;
                accumulator = 0.0;
            } else {
                // At most a couple of frames per render: when the emulator is slower than real
                // time, it slows the game down instead of showing one frame out of many.
                // A GameCube field already contains the newly completed XFB. Show each one.
                const int max_frames = gamecube ? 1 : kMaxFramesPerRender;
                for (int frames = 0; accumulator >= frame_seconds && frames < max_frames; ++frames) {
                    system->run_frame();
                    if (system->stop_reason().empty()) {
                        ++emulated_frames;
                        advanced = true;
                    }
                    accumulator -= frame_seconds;
                }
                // A few fields late can still be made up (see GameSession::run).
                accumulator = std::min(accumulator, 4 * frame_seconds);
            }
            mark(Step::Emulate);  // with the events and any wait for the field's time
            // GameCube advances one NTSC field per step. Use the unrounded rate
            // for speed so the displayed integer field count doesn't bias it.
            if (const double elapsed = static_cast<double>(now - fps_window_start) / counter_freq; elapsed >= 1.0) {
                const double rate = emulated_frames / elapsed;
                std::string speed = title + "  |  " + std::to_string(static_cast<int>(rate + 0.5));
                if (gamecube) {
                    const auto percent = static_cast<int>(100.0 * rate * frame_seconds + 0.5);
                    speed += " fields/s  |  " + std::to_string(percent) + "% speed";
                } else {
                    speed += " fps";
                }
                if (const auto reason = system->stop_reason(); !reason.empty())
                    speed += "  |  STOPPED: " + std::string(reason.substr(0, 120));
                SDL_SetWindowTitle(window, speed.c_str());
                emulated_frames = 0;
                fps_window_start = now;
            }
            if (own_audio) {
                if (run.paused) {
                    audio.clear();
                } else {
                    audio.push(system->audio_samples());
                }
                system->clear_audio_samples();
            } else {
                beeper.update(!run.paused && system->sound_active());
            }

            int width = system->screen_width(), height = system->screen_height();
            SDL_Texture* screen = nullptr;  // the picture, if it never leaves the GPU
            std::uint64_t picture = 0;
            if (gpu_screen) {
                const auto shared = static_cast<ezy::frontend::GameCubeSystem&>(*system).machine().shared_xfb();
                screen = gpu_screen->texture(shared);
                if (screen) picture = shared.id;
            }
            if (screen) {
            } else if (filtered) {
                // Scale the actual XFB to the 4:3 viewport in one GPU pass. An
                // intermediate nearest-neighbour resize duplicates rows and columns.
                auto img = static_cast<ezy::frontend::GameCubeSystem&>(*system).native_image();
                width = img.width;
                height = img.height;
                pixels = std::move(img.argb);
            } else {
                system->render(pixels);
            }
            mark(Step::Image);
            if (!screen && (!texture || width != texture_width || height != texture_height)) {
                if (texture) SDL_DestroyTexture(texture);
                texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, width, height);
                texture_width = width;
                texture_height = height;
                if (texture) SDL_SetTextureScaleMode(texture, filtered ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
            }
            if (!screen && (!texture || !SDL_UpdateTexture(texture, nullptr, pixels.data(), width * static_cast<int>(sizeof(std::uint32_t))))) {
                std::cerr << "Screen upload failed: " << SDL_GetError() << '\n';
                video_error = true;
                break;
            }

            mark(Step::Upload);
            ImGui_ImplSDLRenderer3_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            ImGui::NewFrame();
            ezy::frontend::draw_debugger(*system, run, screen ? screen : texture);
            ImGui::Render();

            SDL_SetRenderDrawColor(renderer, 24, 24, 28, 255);
            SDL_RenderClear(renderer);
            const bool locked = screen && gpu_screen->lock();
            ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
            mark(Step::Interface);
            const bool shown = SDL_RenderPresent(renderer);
            if (locked) gpu_screen->unlock();
            mark(Step::Present);
            if (field_log && advanced) field_log->end_field();
            if (options->benchmark) {
                if (!shown || !system->stop_reason().empty()) {
                    std::cerr << "Presentation benchmark interrupted at " << presented << " fields\n";
                    running = false;
                } else if (advanced) {
                    ++presented;
                    const auto end = SDL_GetPerformanceCounter();
                    if (presented == options->warmup) start = last_change = end;
                    if (presented > options->warmup) {
                        field_ms.push_back(1000.0 * static_cast<double>(end - last_present) / counter_freq);
                        // Compare the game image before the debugger overlay. A
                        // static image is a repeat even if the VI kept running.
                        // A picture that stayed on the GPU counts as new if its copy is.
                        if (picture != prior_picture ||
                            (!picture && (prior_width != width || prior_height != height || pixels != prior_image))) {
                            const double gap = 1000.0 * static_cast<double>(end - last_change) / counter_freq;
                            longest_gap_ms = std::max(longest_gap_ms, gap);
                            if (gap <= 1000.0 / 30.0) ++changes_on_time;
                            ++changed;
                            last_change = end;
                        }
                    }
                    prior_picture = picture;
                    if (!picture && presented >= options->warmup) {
                        prior_width = width;
                        prior_height = height;
                        // The filtered path obtains a fresh native image on each pass.
                        if (filtered) prior_image.swap(pixels);
                        else prior_image = pixels;
                    }
                    last_present = end;
                    // Not while measuring: a busy disk behind it can stop this thread for seconds.
                    if (presented % 500 == 0 && presented <= options->warmup) std::cout << "Presented " << presented << std::endl;
                    if (presented == std::uint64_t{options->warmup} + options->benchmark) {
                        benchmark_complete = !field_log || field_log->save();
                        if (!benchmark_complete) std::cerr << "Could not write " << options->gc_field_log << '\n';
                        const double seconds = static_cast<double>(end - start) / counter_freq;
                        const double tail_ms = 1000.0 * static_cast<double>(end - last_change) / counter_freq;
                        std::cout << "Changed game images: " << changed << "/" << options->benchmark
                                  << ", " << changed / seconds << "/s, longest gap "
                                  << std::max(longest_gap_ms, tail_ms) << " ms, within 33.33 ms: "
                                  << changes_on_time << "/" << changed << '\n';
                        std::cout << "GameCube: " << options->benchmark << " presented fields in " << seconds
                                  << " s, " << options->benchmark / seconds << " fields/s, "
                                  << 100.0 * options->benchmark * frame_seconds / seconds << "% speed" << std::endl;
                        constexpr std::size_t segment = 250;
                        if (field_ms.size() > segment) {
                            for (std::size_t i = 0; i < field_ms.size(); i += segment) {
                                const auto end_index = std::min(i + segment, field_ms.size());
                                const auto ms = std::accumulate(field_ms.begin() + i, field_ms.begin() + end_index, 0.0);
                                std::cout << "Fields " << options->warmup + i + 1 << "-" << options->warmup + end_index
                                          << ": " << 1000.0 * static_cast<double>(end_index - i) / ms << " fields/s\n";
                            }
                        }
                        std::sort(field_ms.begin(), field_ms.end());
                        const auto percentile = [&](std::size_t p) { return field_ms[(p * field_ms.size() - 1) / 100]; };
                        const auto on_time = std::upper_bound(field_ms.begin(), field_ms.end(), 1000.0 / 30.0);
                        std::cout << "Presentation intervals (ms): p50 " << percentile(50) << ", p95 " << percentile(95)
                                  << ", p99 " << percentile(99) << ", worst " << field_ms.back() << ". Within 33.33 ms: "
                                  << (on_time - field_ms.begin()) << "/" << field_ms.size() << std::endl;
                        running = false;
                    }
                }
            }
        }
    }

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();

    gpu_screen.reset();
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return benchmark_complete && !video_error ? 0 : 1;
}
