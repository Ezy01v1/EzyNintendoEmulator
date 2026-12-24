# EzyNintendo: home screen, game library and menus (2026-12-24)

## Intent

Opening EzyNintendo should feel like turning on a console: the games appear on a full
screen, one is picked with an Xbox One pad, and it plays. Today `ezyemu` only opens a game
from the command line and shows debugger windows.

The user asked for the design to be made in Stitch (project "EzyNintendo TV Console
Interface"), and on 2026-12-24 approved it in advance, together with its implementation:
whatever they dislike they will change the next day. They saw and accepted the style of the
library's first version, the list of 17 screens, the settings, the thumbnails and the
animations. They have not reviewed the other screens yet.

## Goals

- Usable from start to finish with an Xbox One pad; a keyboard works too.
- Finds the games already on disk, in any folder layout, and never changes or moves them.
- Readable from a sofa on a 1080p screen, and at any other window size.
- Everything keeps working from the command line exactly as before.

## Non-goals

- Downloading covers or anything else from the internet. No Nintendo logos, characters or
  artwork in the repository. No NES or SNES.
- Mouse support, translation of the interface (it is in Spanish), online features.
- Wii emulation: its tab is visible, dimmed and marked "Próximamente".

What would make it a failure: a menu step that needs the keyboard, a lost save, or a slower
game than from the command line.

## Look

- Logo: `assets/ezy-logo.svg`, traced from the user's `assets/ezy-logo.webp`.
  Cream `#F6E7D3`, orange `#FA9801`.
- **Orange belongs to the brand**: focus outline, current item, main button. Nothing else.
- One accent per console: GB/GBC green `#22C55E`, GBA violet `#A855F7`, N64 red `#E5484D`,
  GameCube indigo `#6366F1`, Wii pale cyan `#7DD3E8`. The near-black background takes a faint
  tint of the focused game's console.
- Flat solid shapes, no blur. 5 % safe margin. Body text at least 28 px on a 1080p screen;
  everything scales with the window's height.
- Type: Bahnschrift, with Segoe UI as the fallback, both read from the user's Windows.
  Stitch drew Afacad Flux and Instrument Sans; shipping them would mean adding font files.

## The 17 screens

| # | Screen | What it does |
|---|---|---|
| 1 | Arranque | The logo assembles, then the library. Any button skips it. |
| 2 | Biblioteca | "Seguir jugando" with the last game large and the recent ones beside it; below, "Todos los juegos" in a row. |
| 3 | Una consola | The same library filtered by a tab, as a grid of covers. |
| 4 | Opciones del juego | Side panel: Jugar, Continuar partida guardada, favorito, Cambiar portada, Ajustes de este juego, Quitar de la biblioteca. |
| 5 | Buscar | On-screen keyboard; results appear while typing. Accents and case are ignored. |
| 6 | Cargando juego | Cover, name and console while the game opens. |
| 7 | Menú de pausa | Over the paused game: Seguir jugando, Guardar partida, Cargar partida, Reiniciar juego, Ajustes, Salir a la biblioteca. |
| 8 | Partidas guardadas | Four slots with a picture, the date and the time; tabs Guardar and Cargar. |
| 9 | Ajustes: Carpetas | The game folders with their number of games; add, remove, search again. |
| 10 | Ajustes: Imagen | Full screen, GameCube resolution 1x–4x, sharper textures, N64 soft filter, real GB/GBC colours, N64 fast mode. |
| 11 | Ajustes: Sonido | Game volume, menu volume, mute. |
| 12 | Ajustes: Mando | Buttons per console, stick dead zone, restore. |
| 13 | Ajustes: General | Animations, show speed, start in full screen, about. |
| 14 | Sin carpeta | First run: "Elige tu carpeta de juegos". |
| 15 | Elegir carpeta | A folder browser for the pad: drives, folders, "Usar esta carpeta". |
| 16 | Sin juegos | "No encontré juegos aquí": choose another folder or search again. |
| 17 | Avisos | One dialog for: pad disconnected, the game did not open, leave without saving, confirmations. |

### Controls

- Menus: D-pad or left stick moves (held, it repeats), A chooses, B goes back, X searches,
  Y opens the game's options, LB/RB change the console, Menu opens the settings.
  Keyboard: arrows, Enter, Esc, X, Y, Q/E, M.
- In a game, **View + Menu together** (Esc on the keyboard) opens the pause menu: Start alone
  belongs to the games. While a menu is open the game is paused and gets no input; every
  button it held is released first.

### Animations

The logo assembles (about 0.9 s); the focused cover grows; the background changes tint; the
console tabs slide; the cover grows to fill the screen when a game starts; the panels slide in. All
of them last 0.25 s or less except the logo, none delays input, and one switch turns them off.

## Library rules

- The console comes from the **file**, not from its folder: `.gb`/`.gbc`, `.gba`,
  `.z64`/`.v64`/`.n64`, and for `.iso`/`.gcm` the disc's magic number (GameCube `C2339F3D` at
  0x1C; Wii `5D1C9EA3` at 0x18, shown as "Próximamente"). An `.iso` with neither is left out.
- Folders are searched with their subfolders. `.zip` files and saves are ignored: they sit
  beside the game they came from and would show it twice.
- The shown name is the file's without the extension, `.nkit` and the "(USA)"-style tags;
  "Mario Kart 64 (USA).z64" is "Mario Kart 64".
- "Quitar de la biblioteca" hides the game. It never deletes a file; adding the folder again
  brings it back.
- Remembered per game: last played, time played, favourite, hidden, cover, own settings.

### Pictures

- Cover, in this order: the one the user chose; an image with the game's name beside it
  (`.png`, `.jpg`); a drawn placeholder with geometric shapes in the console's colour, always the
  same one for the same game.
- "Cambiar portada" offers the images of a folder, or a picture of the game as last seen.
- Every save slot keeps a picture (`<rom>.ssN.png`) beside its state (`<rom>.ssN`). Slot 1 is
  the `.ss1` that F2 and F4 already use, so existing saves appear.
- The GameCube core has no save states: Guardar and Cargar are dimmed there and say that the
  game saves to its memory card.

## Approaches

1. **A new application shell on the existing SDL renderer and Dear ImGui's draw lists**, with
   our own widgets. No new dependency; the game's picture is already drawn this way,
   including the GameCube one that never leaves the GPU. *Chosen.*
2. HTML in an embedded browser (WebView2). Closest to Stitch's output, but it adds a second
   renderer, a runtime dependency and trouble drawing over the game.
3. A UI library such as RmlUi. Styled like CSS, but one more dependency to learn and to feed
   with the GPU picture for little gain at this size.

Within the first: the shell gets **its own loop** in new files instead of reworking
`main.cpp`, which holds the benchmark and debugger loop and is being changed on `gc/indirect`.
`main.cpp` only decides which one to run. About eighty lines of frame pacing are repeated on purpose;
joining them is a later clean-up.

## Architecture

New files under `src/frontend/`:

- `library.hpp/.cpp` — consoles, names, scanning, filtering, searching. No SDL; tested.
- `settings.hpp/.cpp` — settings and per-game records, read from and written to a text file
  in the user's `ezyemu` folder, through a temporary file. No SDL; tested.
- `ui_input.hpp/.cpp` — pad and keyboard events to menu actions, repeat, the View + Menu
  combination, dead zone, button assignment. Tested.
- `picture.hpp/.cpp` — read PNG/JPG and write PNG with Windows' own codecs (WIC).
- `ui_draw.hpp/.cpp` — scale, fonts, colours, logo, covers, hints, rows, switches, sliders.
- `app.hpp/.cpp` — the 17 screens and what moves between them.
- `game_session.hpp/.cpp` — one running game: opening it, its frames, sound, input, slots.

Changes to existing files:

- `System` gains `supports_states()`, `save_state_to(path)` and `load_state_from(path)`.
- GB/GBC and GBA learn the pad (today they only know the keyboard).
- `AudioOut` gains a volume.
- `ezyemu` without arguments opens the interface; with a game it behaves as before.

Settings that a game reads when it opens (the image ones) apply the next time it is opened,
and the screen says so.

## Differences between the drawings and the application

- **Vibration** is drawn in Stitch but no core reports it to the frontend yet: the row is
  dimmed and says "Próximamente".
- **Cancelling a load** is drawn but opening a game is a single step on the main thread, so
  the loading screen has no Cancel.
- **N64 fast mode** (`--gfx-hle`) is one more row in Imagen, off by default as it is on the
  command line. The CPU's JIT (`--cpu-jit`) is not part of it: it is always on.

- **Button list**: Stitch shows it in two columns beside a drawing of a pad; the application uses
  one list, with the console's button on the left and the pad's on the right.
- **Counting games** in the folder browser is limited to one second per folder; past it the
  number is left out.
- Opened from the desktop, the program closes the console window that Windows gives it.

## Errors

A game that does not open, or that stops, shows a dialog with the reason and returns to the
library. A missing folder keeps its row, marked "No encontrada". A damaged settings file is kept as
`.bak` and the defaults are used. A pad that disconnects during a game pauses it.

## Testing

Unit tests (doctest, no window) for the library, the settings and the input. For the
screens, `ezyemu --ui-capture <folder>` draws each of the 17 with sample data to an
image, to compare them with Stitch. What needs a person: the pad in hand, on the full screen.
