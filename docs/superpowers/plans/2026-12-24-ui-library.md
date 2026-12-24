# EzyNintendo interface: implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `ezyemu` without arguments opens a home screen with the game library, usable with an Xbox pad.

**Architecture:** An application shell in new files draws with Dear ImGui's draw lists on SDL's
renderer and owns its loop. Logic that needs no window (library, settings, input) lives in
separate files with unit tests. `main.cpp` only chooses between the shell and today's loop.

**Tech stack:** C++20, SDL3, Dear ImGui, WIC (Windows codecs), doctest.

**Spec:** `docs/superpowers/specs/2026-12-24-ui-library-design.md`

## Global constraints

- Build only with the CMake presets. One heavy build at a time; ask before building while the
  other session measures.
- No new third-party dependency and no font or artwork files other than the user's logo.
- Interface text in Spanish; code, comments and commits in English; no attribution lines.
- `ezyemu <game> [options]` behaves exactly as before, benchmarks included.
- Orange `#FA9801` is only for the logo, the focus and the main button.
- Never write to, move or delete a game file.
- Do not touch `pendientes/recordatorios.md` or the branch `gc/indirect`.

## Review focus

1. Paths with accents or non-Latin letters ("Pokémon") are scanned, saved, reloaded and opened.
2. A folder that was removed or a drive that is unplugged: no crash; its games disappear and the
   folder stays, marked.
3. The settings file is damaged or from a newer version: unknown keys are ignored, bad values keep
   the default, no games are lost from disk.
4. Buttons held while the pause menu opens do not stay pressed in the game, and the A that closes
   the menu does not reach it.
5. Two games with the same name on different consoles or folders are two records.

---

### Task 1: Library

**Files:** create `src/frontend/library.hpp`, `src/frontend/library.cpp`, `tests/frontend/test_library.cpp`;
modify `tests/frontend/CMakeLists.txt`.

**Produces** (namespace `ezy::frontend`):
`enum class Console { GameBoy, Gba, N64, GameCube, Wii }`;
`struct Game { std::filesystem::path path; std::string title; Console console; }`;
`std::optional<Console> console_of(const std::filesystem::path&)`;
`std::string clean_title(std::string_view stem)`;
`std::string fold(std::string_view utf8)` (lower case, no accents);
`bool matches(std::string_view title, std::string_view query)`;
`std::vector<Game> scan(const std::filesystem::path& folder)`;
`std::string to_utf8(const std::filesystem::path&)`, `std::filesystem::path from_utf8(std::string_view)`.

- [ ] Tests: `clean_title("Mario Kart 64 (USA)") == "Mario Kart 64"`;
  `clean_title("Super Mario Sunshine (USA).nkit") == "Super Mario Sunshine"`;
  `clean_title("Mario Kart - Double Dash!! (USA).nkit") == "Mario Kart: Double Dash!!"`;
  a name made only of tags is kept; `matches("Pokémon Silver", "pokemon s")`; an `.iso` with the
  GameCube magic, one with Wii's, and one with neither; a scan of a temporary tree with a
  `.zip`, an `.eep`, subfolders and `Pokémon.gbc`; a missing folder gives an empty list.
- [ ] Run, see them fail; implement; run, see them pass; commit.

### Task 2: Settings

**Files:** create `src/frontend/settings.hpp`, `src/frontend/settings.cpp`, `tests/frontend/test_settings.cpp`.

**Produces:** `struct ImageSettings { int gc_scale = 3; bool gc_anisotropic = true, n64_filter = true, gb_colors = true, n64_fast = false; }`;
`struct GameRecord { std::int64_t last_played = 0; std::int64_t seconds = 0; bool favorite = false, hidden = false; std::string cover; std::optional<ImageSettings> image; }`;
`struct Settings { std::vector<std::string> folders; ImageSettings image; int game_volume = 80, menu_volume = 50; bool mute = false; int dead_zone = 15; bool animations = true, show_speed = false, full_screen = true; std::array<ButtonMap, 4> buttons; std::map<std::string, GameRecord> games; }` (keys are UTF-8 paths);
`Settings parse_settings(std::string_view)`, `std::string format_settings(const Settings&)`,
`Settings load_settings(const std::filesystem::path&)`, `bool save_settings(const Settings&, const std::filesystem::path&)`.

- [ ] Tests: format → parse gives the same values with two folders, accents and a record with its own
  image settings; unknown keys ignored; `game_volume=900` clamps to 100 and `=abc` keeps 80; two
  games with one title and different paths stay apart; an unreadable file is kept as `.bak`.
- [ ] Red, green, commit.

### Task 3: Input

**Files:** create `src/frontend/ui_input.hpp`, `src/frontend/ui_input.cpp`, `tests/frontend/test_ui_input.cpp`.

**Produces:** `enum class PadButton { A, B, X, Y, Lb, Rb, View, Menu, Up, Down, Left, Right, Count }`;
`using ButtonMap = std::array<PadButton, 8>` (physical → what the console's mapping sees);
`enum class Action { None, Up, Down, Left, Right, Accept, Back, Search, Options, PrevTab, NextTab, Settings }`;
`class Navigator { void button(PadButton, bool down, double now); void stick(float x, float y, double now); std::vector<Action> take(double now); void clear(); }`;
`class PauseChord { bool button(PadButton, bool down); }` (true once, when View and Menu are both held);
`std::int16_t apply_dead_zone(std::int16_t value, int percent)`; `void assign(ButtonMap&, PadButton physical, PadButton target)` (swaps).

- [ ] Tests: a held direction repeats after 0.40 s and then every 0.10 s; the stick acts past 0.5 and
  rearms below 0.3; Accept never repeats; the chord fires once in either order and again only after
  both are released; dead zone 15 % gives 0 at 10 % and full range at 100 %; `assign` keeps a permutation.
- [ ] Red, green, commit.

### Task 4: Consoles

**Files:** modify `system.hpp`, `gameboy_system.*`, `gba_system.*`, `n64_system.*`, `audio_out.hpp`; create `picture.hpp/.cpp`.

**Produces:** in `System`: `virtual bool supports_states() const { return false; }`,
`virtual bool save_state_to(const std::filesystem::path&) { return false; }`,
`virtual bool load_state_from(const std::filesystem::path&) { return false; }`; F2/F4 call them with
the `.ss1`. GB and GBA: `handle_gamepad_button/axis` (A→A, B and X→B, View→Select, Menu→Start,
LB/RB→L/R, D-pad and left stick→D-pad) combined with the keyboard. `AudioOut::set_gain(float)`.
`std::optional<Picture> read_picture(path)`, `bool write_png(path, int w, int h, std::span<const std::uint32_t> argb)`.

- [ ] Tests: a PNG written and read back is identical; a text file named `.png` gives nothing.
- [ ] Existing suites still pass; commit.

### Task 5: Running a game

**Files:** create `src/frontend/game_session.hpp/.cpp`.

**Produces:** `class GameSession` with `static std::unique_ptr<GameSession> open(const Game&, const ImageSettings&, SDL_Renderer*, std::string& error)`,
`void frame()`, `void draw(ImVec2 from, ImVec2 size, ImU32 tint)`, `void set_paused(bool)`, `void reset()`,
input forwarding, `bool save_slot(int)`, `bool load_slot(int)`, `SlotInfo slot(int) const`, `Picture capture()`, `int speed_percent()`.

- [ ] Same creation options as `main.cpp` for each console; `set_paused(true)` releases every held
  button and stick; commit.

### Task 6: Screens

**Files:** create `src/frontend/ui_draw.hpp/.cpp`, `src/frontend/app.hpp/.cpp`; modify `main.cpp`, `src/frontend/CMakeLists.txt`.

**Produces:** `int run_app(const AppOptions&)`, `struct AppOptions { std::filesystem::path capture; }`.

- [ ] The 17 screens of the spec, with its texts, colours, controls and animations.
- [ ] `ezyemu --ui-capture <folder>` writes one PNG per screen with sample data and exits.
- [ ] Look at the 17 pictures against Stitch and fix what is cut, small or overlapping; commit.

### Task 7: Check the whole

- [ ] Debug and Release builds; every CTest suite; a command-line run of a game as before.
- [ ] Open the interface with the user's folder, start a game, pause, save, load, go back.
- [ ] Commit and push.
