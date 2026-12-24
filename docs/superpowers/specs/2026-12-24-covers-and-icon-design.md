# Real covers and the program's icon

Approved by the user on 2026-12-24.

**Why:** the user wants every game to have presence in the library, with its real box; and the
taskbar shows Windows' generic icon.

## Covers

- **Approaches.** (A) *Chosen:* EzyNintendo looks for missing covers by itself and keeps them, so
  new games get theirs too. (B) Fetching them once by hand beside each game: nearly no work and
  the program never connects, but every new game needs it again.
- This replaces the non-goal "downloading covers" of `2026-12-24-ui-library-design.md`.
- Source: the public `libretro-thumbnails` repositories (`Named_Boxarts`), by the file's name.
  Tried in order: the exact name, the name with its region alone, then the common regions. A file
  there may be a link to another: it is followed.
- What leaves the PC: the names asked for, nothing else. "Buscar portadas en internet" in Ajustes >
  General turns it off; the covers already saved stay.
- Order: the one the user chose, an image beside the game, the downloaded one, the drawing.
- Saved in the user's `ezyemu/covers/<console>/`, never beside the games nor in the repository. A game
  without a cover is asked for again after a week, or with "Buscar juegos nuevos ahora".
- On its own thread. Without a connection it stops until the next start; nothing is shown.
- Boxes are shown whole, each with its shape (N64 wide, GameCube tall, Game Boy square), all with the
  same height in a row. The drawings take the shape of their console's box.

## Icon

The logo's E with its cross on a dark rounded square; the whole word cannot be read at 16 pixels.
`tools/make_icon.py` draws `src/frontend/ezyemu.ico` from the polygons in `logo.hpp`; it goes in the
executable, and SDL gives it to the window and the taskbar.
