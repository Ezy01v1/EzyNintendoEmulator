# GameCube GX Indirect Texturing Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Port Dolphin master's GX indirect texturing (indirect lookups, static and dynamic matrices, wrap, add-previous, bump alpha) so Mario Kart: Double Dash!!'s attract-demo race runs past field 4291 and renders.

**Architecture:** `make_pixel_key` reads the indirect registers into `PixelShaderKey` (per-stage BP 0x10–0x1F command, the number of indirect stages, the map and coordinate of each indirect stage in use). `pixel_constants` reads the matrices (BP 0x06–0x0E) and coordinate scales (BP 0x25/0x26) into `PixelConstants`. The HLSL generator writes Dolphin's `WriteStage` indirect code per key. `TextureCache` binds the textures the key uses, including indirect maps.

**Tech Stack:** C++20, MSVC Build Tools 2022, CMake presets, doctest, Direct3D 11 (WARP for tests), D3DCompiler ps_5_0.

**Spec:** `docs/superpowers/specs/2026-12-02-gamecube-gx-indirect-design.md`

## Global Constraints

- Branch `gc/indirect`. Never commit to `main`. Code, comments and commits in English; docs and notes in Spanish. No attribution lines in commits.
- Build only with presets: `cmake --preset default` (when CMake files change), `cmake --build --preset debug|release`, `ctest --preset debug`. `/W4` clean.
- No new dependencies. `ezy_gc` must not include Direct3D.
- Nothing is silently ignored: unimplemented features throw `GxError` naming the register. Store-only fields carry an "accepted, no effect" comment.
- No per-game hacks. Behaviour follows Dolphin master (`VideoCommon/PixelShaderGen.cpp` `GetPixelShaderUid`/`WriteStage`, `BPMemory.h`, `PixelShaderManager.cpp`, `BPStructs.cpp`, read 2026-12-02) and is cited in comments.
- WARP tests compare exact values.
- Never commit the MKDD ISO (`E:/Rom nintendo/Mario Kart Double Dash/Mario Kart - Double Dash!! (USA).nkit.iso`).
- Run `ctest` in the foreground, never two runs at once. The 5400-field MKDD run (about 20 min in Release) runs in the background.
- Use the Edit tool for C++ string literals containing `\n` (shell heredocs turn them into real newlines).

## Review Focus

1. A matrix or scale animated every frame (water) must not create a new shader: the key does not depend on BP 0x06–0x0E or 0x25/0x26. Task 1 test "indirect matrices and scales stay out of the key".
2. A TEV stage whose `bt` names an indirect stage at or past `ind_stages` gets no offset and no bump alpha, but its wrap and add-previous still apply. Task 2 test "WARP indirect: a missing indirect stage only wraps".
3. An indirect stage used with no texgens must still have its map bound and be read at (0, 0). Task 3 test "an indirect map is bound and read at (0, 0) without texgens".
4. A negative matrix shift (`17 - scale < 0`, a left shift) and column C's bit 23 (ignored by hardware) must decode as Dolphin does. Task 1 test "indirect matrices decode as PixelShaderManager", Task 2 test "WARP indirect: static matrix".
5. Garbage in the indirect command of a stage past `stages` must neither throw nor change the key. Task 1 test "indirect state of unused stages is ignored".

---

### Task 1: Key and constants

**Files:**
- Modify: `src/core/gc/gx/pixel_key.hpp`, `src/core/gc/gx/pixel_key.cpp`
- Modify: `src/core/gc/gx_d3d11/d3d11_backend.cpp:101` (`static_assert(sizeof(PixelConstants) == 448, ...)`)
- Test: `tests/gc/test_pixel_key.cpp`

**Interfaces:**
- Produces (all in `ezy::gc::gx`):
  - `struct IndirectStageKey { bool used = false; std::uint8_t texmap = 0, texcoord = 0; bool operator==(const IndirectStageKey&) const = default; };`
  - `PixelShaderKey` gains `std::uint8_t ind_stages = 0;` (BP 0x00 bits 16–18) and `std::array<IndirectStageKey, 4> indirect{};`. Only `i < ind_stages` with `used` set carry a map and coordinate. The coordinate is the IREF value, or 0 if it is not below `texgens`.
  - `TevStageKey` gains `std::uint32_t indirect = 0;` (BP 0x10 + n & 0x1FFFFF). `texcoord` is now always recorded (TEV order coordinate, or 0 if not below `texgens`), not only when the stage samples.
  - `TevStageKey::ras` may be 5 (bump alpha) or 6 (normalized bump alpha).
  - `PixelConstants` gains, after `fog_int`: `std::array<std::array<std::int32_t, 4>, 2> ind_scale{};` (`{ss0, ts0, ss1, ts1}` from BP 0x25 and 0x26) and `std::array<std::array<std::int32_t, 4>, 6> ind_matrix{};` (rows `2k = {ma, mc, me, 17 - scale}` and `2k + 1 = {mb, md, mf, 17 - scale}`). Size 448 bytes.
  - `PixelShaderKey::hash()` mixes `ind_stages`, every `indirect[i]` for `i < ind_stages`, and each used stage's `indirect` and `texcoord`.
- Decoding, matrix k (BP A = 0x06 + 3k, B = 0x07 + 3k, C = 0x08 + 3k):
  - entries are signed 11-bit (`int32(v << 21) >> 21`): `ma` = A bits 0–10, `mb` = A bits 11–21; `mc`/`md` from B; `me`/`mf` from C;
  - `scale = (A >> 22 & 3) | (B >> 22 & 3) << 2 | (C >> 22 & 1) << 4`.
- Used indirect stages: bit `bt` (cmd bits 0–1) is set for each stage `n < stages` whose command is active (`bs` bits 7–8 or `matrix_index` bits 9–10 non-zero). IREF (BP 0x27): map = bits `6i..6i+2`, coordinate = bits `6i+3..6i+5`.
- Errors, only for stages `n < stages`, each a `GxError` carrying the register `0x10 + n`:
  - `matrix_index == 0 && matrix_id != 0` (matrix_id is bits 11–12);
  - `bt < ind_stages && matrix_index != 0 && matrix_id == 3`.
  - Raster channels 2–4 still throw (register `0x28 + n / 2`). 5 and 6 no longer do.
- `lb_utclod` (bit 19) is kept in `indirect` but has no effect: comment it as Dolphin's unimplemented LOD source.

- [ ] **Step 1: Replace the obsolete subcases and write the failing tests** in `tests/gc/test_pixel_key.cpp`:
  - Remove the subcases "indirect texturing", "indirect command of an unused stage is fine" and "bump alpha as the raster channel" from "unsupported pixel features stop with an error".
  - `TEST_CASE("the key records indirect commands and the indirect stages in use")`:
    - set `bp(0x00, 2u | 2u << 16)` (2 texgens, 2 indirect stages, 1 TEV stage);
    - set `bp(0x10, 1u | 1u << 9)` (bt 1, matrix 0);
    - set `bp(0x27, 3u << 6 | 1u << 9 | 5u | 7u << 3)`.
    - Expect:
      - `stage[0].indirect == (1u | 1u << 9)`;
      - `ind_stages == 2`;
      - `indirect[0].used == false`;
      - `indirect[1] == IndirectStageKey{true, 3, 1}`.
    - With IREF coordinate 7 for stage 1 instead, expect `indirect[1].texcoord == 0`.
  - `TEST_CASE("indirect state of unused stages is ignored")`:
    - set `bp(0x11, 0x1FFFFF)` with 1 TEV stage;
    - expect no throw, and the key equal to the default key's.
  - `TEST_CASE("indirect matrices and scales stay out of the key")`:
    - writing BP 0x06–0x0E and 0x25/0x26 changes `pixel_constants` but not `make_pixel_key`;
    - the hash is equal too.
  - `TEST_CASE("indirect matrices decode as PixelShaderManager")`:
    - set `bp(0x09, 0x7FFu | 0x001u << 11 | 3u << 22)`;
    - set `bp(0x0A, 0x400u | 0x3FFu << 11 | 2u << 22)`;
    - set `bp(0x0B, 5u | 0x7FBu << 11 | 3u << 22)` (bit 23 set and ignored).
    - Expect:
      - `ind_matrix[2] == {-1, -1024, 5, 17 - 27}`;
      - `ind_matrix[3] == {1, 1023, -5, 17 - 27}` (scale = 3 | 2 << 2 | 1 << 4 = 27).
  - `TEST_CASE("indirect coordinate scales come from RAS1_SS0/1")`:
    - set `bp(0x25, 1u | 2u << 4 | 3u << 8 | 4u << 12)` and `bp(0x26, 5u | 6u << 4 | 7u << 8 | 8u << 12)`;
    - expect `ind_scale[0] == {1, 2, 3, 4}` and `ind_scale[1] == {5, 6, 7, 8}`.
  - `TEST_CASE("invalid indirect commands stop with an error")`:
    - `bp(0x10, 1u << 11)` (matrix off, id S) throws `GxError`;
    - `bp(0x00, 1u << 16)` plus `bp(0x10, 1u << 9 | 3u << 11)` throws;
    - the same command with `ind_stages == 0` does not throw.
  - `TEST_CASE("bump alpha is a raster channel")`:
    - set `bp(0xC0, cc(kCZero, kCZero, kCZero, kCRasColor))` and `bp(0x28, 5u << 7)`;
    - expect `stage[0].ras == 5`, with no throw.
- [ ] **Step 2: Run them to see them fail.** Run `cmake --build --preset debug --target ezy_gc_tests`. Expect compile errors: `IndirectStageKey`, `ind_matrix` and the other new names do not exist yet.
- [ ] **Step 3: Implement** the interfaces above in `pixel_key.hpp/.cpp`:
  - delete the BP 0x10 throw;
  - update the header comments (the `ras` line and `make_pixel_key`'s list of throws) and the 448-byte `static_assert`.
- [ ] **Step 4: Run the tests and see them pass.** Run `cmake --build --preset debug` and then `ctest --preset debug -R ezy_gc_tests`. Expect PASS.
- [ ] **Step 5: Commit.** Message: `GameCube GX: indirect texturing state in the pixel key and constants`

### Task 2: HLSL generation and WARP tests

**Files:**
- Modify: `src/core/gc/gx_d3d11/hlsl_gen.cpp`
- Create: `tests/gc_d3d11/test_d3d11_indirect.cpp`
- Modify: `tests/gc_d3d11/CMakeLists.txt` (add the file), `tests/gc_d3d11/test_d3d11_tev.cpp` (the sweep)

**Interfaces:**
- Consumes: Task 1's `PixelShaderKey::ind_stages`, `indirect[]`, `TevStageKey::indirect`, `texcoord`, `ras` 5/6, and `PixelConstants::ind_scale`, `ind_matrix`.
- Produces: `generate_pixel_shader` emits the following (HLSL names fixed for review):
  - cbuffer, appended after `fog_i`: `int4 ind_scale[2]; int4 ind_matrix[6];`;
  - declarations at the start of `main`: `int alphabump = 0; int2 wrappedcoord, tempcoord, indtevtrans;` (`int2 tevcoord` stays declared once);
  - when `texgens == 0`: `int2 fixpoint_uv0 = int2(0, 0);`.
- Generated code, transcribing `WriteStage`:
  - **Indirect lookups**, before stage 0. For each `i < ind_stages` with `indirect[i].used`:
    - `tempcoord = fixpoint_uv<c> >> int2(ind_scale[i/2].<xy|zw>)`, with `.xy` for even `i` and `.zw` for odd `i`;
    - `int3 iindtex<i> = sample_texture(tex<m>, samp<m>, <m>, tempcoord).abg`.
  - **Per stage, always.** Bump alpha, matrix, wrap, add-previous and s24 overflow come before sampling. Let `tc = texcoord`, and `has_ind = bt < ind_stages`.
    - **Bump alpha.** If `has_ind && bs != 0`: `alphabump = (iindtex<bt>.<x|y|z> << {0,5,4,3}[fmt]) & 248`.
    - **Matrix.** If `has_ind && matrix_index != 0`:
      - `int3 iindtevcrd<n> = iindtex<bt> >> {0,3,4,5}[fmt]`;
      - add the bias to the bias fields (S=x, T=y, U=z): `-128` for ITF_8, `1` otherwise;
      - `mtx = 2 * (matrix_index - 1)`.
      - Static (id 0): `indtevtrans = int2(dot(ind_matrix[mtx].xyz, crd), dot(ind_matrix[mtx+1].xyz, crd)) >> 3`.
      - Dynamic S (id 1): `int2(fixpoint_uv<tc> * crd.xx) >> 8`.
      - Dynamic T (id 2): `int2(fixpoint_uv<tc> * crd.yy) >> 8`.
      - Then `if (ind_matrix[mtx].w >= 0) indtevtrans >>= ind_matrix[mtx].w; else indtevtrans <<= -ind_matrix[mtx].w;`.
      - Otherwise `indtevtrans = int2(0, 0)`.
      - Use `dot` on `int3` (HLSL integer dot), not Dolphin's `idot` helper.
    - **Wrap.** For `sw` and `tw` independently:
      - 0: `fixpoint_uv<tc>.x`;
      - 1–5: `fixpoint_uv<tc>.x & (((256 >> (sw - 1)) << 7) - 1)`;
      - 6 and 7: `0`.
    - **Add-previous.** `tevcoord = wrappedcoord + indtevtrans`, or `+=` with `fb_addprev`.
    - **s24 overflow.** `tevcoord = (tevcoord << 8) >> 8`.
    - **Shortcut.** When `indirect == 0`, emit only `tevcoord = (fixpoint_uv<tc> << 8) >> 8;`, which is today's code but written for every stage, not only sampling ones.
    - **Sampling.** A sampling stage reads `sample_texture(..., tevcoord)` as now.
  - **Raster table.** 5 → `int4(alphabump, alphabump, alphabump, alphabump)`; 6 → `int4(1, 1, 1, 1) * (alphabump | (alphabump >> 5))`. Then the swap swizzle as for other channels.
- The test file's C++ model is a direct transcription of the same arithmetic (`int` math, arithmetic shifts), used only to compute expected values.

- [ ] **Step 1: Write the failing WARP tests** in `tests/gc_d3d11/test_d3d11_indirect.cpp`.
  - Harness, on WARP (as `Tev` in `test_d3d11_tev.cpp`):
    - a full-screen quad whose texcoord 0 runs over 0..640 and 0..528 with `q = 1`, so pixel (x, y) has `fixpoint_uv0 = (128x + 64, 128y + 64)` (texel centres), with `texdims[0].zw = 1`;
    - a 64×64 coordinate texture on map 0, texel (x, y) = `rgba(4x, 4y, 0, 255)`, point-sampled with clamp;
    - indirect textures on map 1, sampled point and clamp;
    - stage 0 samples map 0 with colour `d = texc` (`cc(kCZero, kCZero, kCZero, 8)`), so the read-back pixel names the texel the final `tevcoord` hit.
  - Expected values come from the C++ model at `fixpoint = 128x + 64`. Choose values where an error of ±1 in `fixpoint_uv` cannot change the texel read (offsets that are multiples of 128, dynamic factors of 256).
  - Check a 4×4 block of pixels per case. The tests:
    - `TEST_CASE("WARP indirect: static matrix")`:
      - ITF_8 with S/T bias;
      - matrix 0 = identity × 2^k with a positive shift (`scale` 10 → `w = 7`, `>> 7`), and once with a negative shift (`scale` 24 → `w = -7`, `<< 7`).
    - `TEST_CASE("WARP indirect: format, bias and coordinate scale")`:
      - ITF_5 and ITF_3 with the `+1` bias;
      - RAS1_SS0 `ss0 = ts0 = 1` (the indirect texture read at half the coordinate).
    - `TEST_CASE("WARP indirect: dynamic S and T matrices")`.
    - `TEST_CASE("WARP indirect: wrap 256 and 0")`.
    - `TEST_CASE("WARP indirect: add previous")`: two stages; stage 0 applies an offset and does not sample; stage 1 uses `fb_addprev` and samples.
    - `TEST_CASE("WARP indirect: a missing indirect stage only wraps")`: `bt = 1` with `ind_stages = 1`, `sw = 1`.
    - `TEST_CASE("WARP indirect: bump alpha")`:
      - raster channel 5 with `bs = S` and ITF_8, and with `bs = T` and ITF_5;
      - raster channel 6;
      - a later stage with `bs = 0` keeping the earlier value.
- [ ] **Step 2: Extend the sweep.** In `TEST_CASE("every generated shader compiles")`:
  - set `key.ind_stages = pick(5)` and random `indirect[i]` for `i < ind_stages`;
  - per stage, set a random valid `indirect`: `matrix_id` 0–2 when `matrix_index != 0`, else 0;
  - pick `ras` from `{0, 1, 5, 6, 7}`;
  - set `texcoord` whether or not the stage samples.
- [ ] **Step 3: Run to see the new tests fail.** Run `cmake --preset default`, then `cmake --build --preset debug`, then `ctest --preset debug -R ezy_gc_d3d11_tests`. Expect the indirect cases to fail, because `generate_pixel_shader` ignores the indirect state.
- [ ] **Step 4: Implement** the generation above in `hlsl_gen.cpp`. Cite `WriteStage` and the lookup loop of `GeneratePixelShaderCode` in comments.
- [ ] **Step 5: Run the tests and see them pass.** Run `ctest --preset debug -R ezy_gc_d3d11_tests`. Expect PASS, with the existing TEV/texture tests unchanged.
- [ ] **Step 6: Commit.** Message: `GameCube GX: indirect texturing in the generated pixel shader`

### Task 3: Bind the textures the key uses

**Files:**
- Modify: `src/core/gc/gx/texture_cache.cpp:108-122`, `src/core/gc/gx/texture_cache.hpp` (comment)
- Test: `tests/gc_d3d11/test_d3d11_indirect.cpp`

**Interfaces:**
- Consumes: `DrawState::pixel` (Task 1's key, filled by `draw_state`).
- Produces: `void TextureCache::bind_draw_textures(const State& state, DrawState& draw)`. The signature is unchanged, but binding is now driven by `draw.pixel`:
  - the map of every stage `n < stages` with `stage[n].texture`;
  - the map of every `indirect[i]` with `i < ind_stages` and `used`, even when `texgens == 0`.
  - Each map is bound once, with its sampler, as now.

- [ ] **Step 1: Write the failing test** `TEST_CASE("an indirect map is bound and read at (0, 0) without texgens")`, end to end through `gx::State`, following the setup in `test_d3d11_draw.cpp`:
  - an I8 texture on map 1 in a small MEM1 buffer, texel (0, 0) = 0x9C and other texels different;
  - GENMODE with 0 texgens and 1 indirect stage;
  - IREF stage 0 → map 1, coordinate 0;
  - BP 0x10 with `bs = S`, ITF_8;
  - TEV order channel 5;
  - stage 0's colour `d = rasc`.
  - Draw with `draw_state` → `bind_draw_textures` → `draw`.
  - Expect every pixel `rgba(0x98, 0x98, 0x98, ...)`, since `0x9C & 248 = 0x98`.
- [ ] **Step 2: Run to see it fail.** Run `ctest --preset debug -R ezy_gc_d3d11_tests`. Expect a backend error or a wrong pixel: map 1 is not bound.
- [ ] **Step 3: Implement** `bind_draw_textures` from the key.
- [ ] **Step 4: Run the tests and see them pass.** Run `ctest --preset debug`. Expect 13/13.
- [ ] **Step 5: Commit.** Message: `GameCube GX: bind indirect texture maps`

### Task 4: MKDD attract demo

**Files:**
- Modify or create: `docs/progress/2026-11-24-gamecube-mkdd-title.md` (append a dated "Texturas indirectas" section) or a new `docs/progress/2026-12-02-gamecube-mkdd-indirect.md`
- Modify: whatever the next stop needs (each with its test, cited from Dolphin)

**Interfaces:**
- Consumes: Tasks 1–3 merged on `gc/indirect`.

- [ ] **Step 1: Build Release.** Run `cmake --build --preset release`.
- [ ] **Step 2: Run MKDD in the background:** `build/release/.../ezy_gc_runner "E:/Rom nintendo/Mario Kart Double Dash/Mario Kart - Double Dash!! (USA).nkit.iso" --gx-warp --fields 5400 --screenshot build/gc/indirect/mkdd.bmp --screenshot-every 150` (about 20 min). Expect it to pass field 4291 with no `GxError`.
- [ ] **Step 3: Handle any stop.** Each stop before field 5400 (`GxError` or another error) gets the same treatment as GX Task 7: Dolphin's behaviour, cited, with a test, then re-run.
- [ ] **Step 4: Check the race renders.** Inspect the screenshots after field 4291 for the race (track, karts, HUD).
- [ ] **Step 5: Write the progress log** (Spanish). Cover: what stopped, what was fixed, which fields show the race and what is visible.
- [ ] **Step 6: Commit.** Message: `GameCube GX: MKDD attract demo progress`

### Task 5: Final checks and notes

**Files:**
- Modify: `pendientes/recordatorios.md`

- [ ] **Step 1: Run the full suite.** Run `ctest --preset debug` in the foreground. Expect 13/13 passed.
- [ ] **Step 2: Check the Release build.** Run `cmake --build --preset release`. Expect no warnings (`/W4`).
- [ ] **Step 3: Update `pendientes/recordatorios.md`.**
  - In the GameCube section, mark indirect texturing done and state the next GX step (from the MKDD log).
  - Add a bitácora line dated 2026-12-02.
- [ ] **Step 4: Commit and push.**
  - Commit message: `Notes: GameCube GX indirect texturing`.
  - Run `git push -u origin gc/indirect`.
  - The user opens the PR in the browser; `gh` is not logged in.
