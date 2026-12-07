# GameCube, GX: texturas indirectas (2026-12-02)

## Para qué

Continuación del subproyecto 2 (GX en Direct3D 11, `2026-11-24-gamecube-gx-design.md`), fusionado
en `main` con el PR #21. Mario Kart: Double Dash!! (MKDD) llega a su pantalla de título en WARP,
pero si se deja el título sin pulsar Start, el juego arranca una carrera de demostración que se
detiene en el campo 4291 con `GxError` en BP 0x10 (comando indirecto de la etapa TEV 0). Las
carreras también usan texturas indirectas. Objetivo: **que la demo de carrera corra y se dibuje**,
con el comportamiento de Dolphin master y pruebas exactas, como el resto del GX.

Las texturas indirectas son la forma en que el GX deforma coordenadas de textura con otra textura:
una "etapa indirecta" lee una textura (agua, calor, reflejos, relieve) y sus valores, pasados por
una matriz, desplazan las coordenadas con que una etapa TEV normal muestrea su propia textura.
También pueden dar un "bump alpha" como canal de rasterizado.

## Metas

1. `ezy_gc_runner "<MKDD>" --gx-warp --fields 5400 --screenshot build/gc/indirect/mkdd.bmp
   --screenshot-every 150` pasa del campo 4291 sin `GxError` y la carrera de demostración se ve
   en las capturas (descrita en el registro de progreso).
2. Pruebas exactas en WARP de las búsquedas indirectas: matriz estática, matrices dinámicas S y T,
   formato y sesgo, escala de coordenadas, wrap, suma con la etapa anterior y bump alpha,
   comparando colores exactos con un modelo en C++ de la aritmética de Dolphin.
3. Nada se ignora en silencio: lo que Dolphin marca como inválido (`ASSERT`) se detiene con
   `GxError` nombrando el registro.
4. `ctest --preset debug` 13/13 y compilación Release `/W4` limpia.

## No metas

- LOD de textura con coordenadas sin modificar (bit `lb_utclod`, BP 0x10 bit 19): Dolphin lo
  ignora y calcula el LOD con las derivadas de las coordenadas finales; aquí igual (ver
  Desviaciones).
- El "patrón de ruido" de la consola cuando una etapa TEV referencia una etapa indirecta que no
  existe: Dolphin omite la operación indirecta; aquí igual.
- Rendimiento, otras APIs, mejoras visuales.
- Lo demás que MKDD pida después del campo 5400 (se anota como siguiente paso si aparece).

## Anti-metas

- Trucos por juego.
- Que `ezy_gc` incluya Direct3D.
- Dependencias nuevas.

## Restricciones

- Las del GX (spec y plan del 2026-11-24): C++20, MSVC 2022, presets de CMake, `/W4` limpio,
  WARP para pruebas con valores exactos, fuentes citadas de Dolphin master
  (`VideoCommon/PixelShaderGen.cpp`, `BPMemory.h`, `PixelShaderManager.cpp`, `BPStructs.cpp`,
  leídos el 2026-12-02), nunca subir la ISO de MKDD.
- Rama `gc/indirect` desde `main`. Código, comentarios y commits en inglés; documentos en español.

## Enfoques considerados

| | Qué es | A favor | En contra |
|---|---|---|---|
| **Código generado por clave (elegido)** | La configuración indirecta (por etapa TEV: BP 0x10–0x1F; etapas indirectas en uso con su mapa y coordenada: BP 0x27; número de etapas indirectas: BP 0x00) va en `PixelShaderKey`; las matrices (BP 0x06–0x0E) y escalas (BP 0x25/0x26) van en `PixelConstants`. El generador escribe el código de cada etapa como `WriteStage` de Dolphin | Igual que el resto del TEV de este backend y que el generador especializado de Dolphin; el compilador HLSL elimina lo que no se usa; cambiar una matriz no recompila | Más variantes de sombreador (una por combinación indirecta) |
| Todo en constantes (estilo "ubershader") | Un solo sombreador lee la configuración indirecta del búfer de constantes y ramifica en tiempo de ejecución | Menos sombreadores | No es como trabaja el resto de este backend; ramas por píxel más lentas en la GPU; dos modelos del TEV que mantener |
| Calcular las coordenadas indirectas en la CPU | — | — | Imposible: dependen del valor de una textura en cada píxel |

Decisión del agente (el usuario delegó las decisiones de GameCube el 2026-11-21): el primero, por
coherencia con el GX existente. Las matrices y escalas van en constantes, como en Dolphin
(`I_INDTEXMTX`, `I_INDTEXSCALE`), para que los juegos que las animan cada cuadro (agua) no
generen sombreadores nuevos.

## El diseño

### Registros (BP)

Ya se almacenan todos (`gx::State` guarda cualquier registro BP válido); lo nuevo es leerlos:

- **BP 0x00 GENMODE bits 16-18**: número de etapas indirectas (0-4).
- **BP 0x06-0x0E IND_MTX**: tres matrices de 2×3, cada una en tres registros (columnas A, B, C).
  Columna A: `ma` bits 0-10, `mb` 11-21 (con signo, 11 bits) y bits 22-23 de la escala; B: `mc`,
  `md` y bits 2-3 de la escala; C: `me`, `mf` y el bit 22 como bit 4 de la escala (el hardware
  ignora el bit 23 que el SDK escribe). Escala = 0..31; Dolphin sube `17 - escala` como
  desplazamiento.
- **BP 0x0F IND_IMASK**: aceptado, sin efecto (Dolphin `BPWritten` no hace nada).
- **BP 0x10-0x1F IND_CMD** (uno por etapa TEV, 21 bits): `bt` 0-1 (etapa indirecta), `fmt` 2-3
  (ITF_8/5/4/3), `bias` 4-6 (S, T, U), `bs` 7-8 (bump alpha: off, S, T, U), `matrix_index` 9-10
  (off, matriz 0-2), `matrix_id` 11-12 (estática, dinámica S, dinámica T), `sw` 13-15 y `tw`
  16-18 (wrap: off, 256, 128, 64, 32, 16, 0; 7 actúa como 0), `lb_utclod` 19, `fb_addprev` 20.
- **BP 0x25/0x26 RAS1_SS0/1**: escala de la coordenada de cada etapa indirecta (`>> ss`, `>> ts`,
  4 bits cada uno): 0x25 etapas 0 y 1, 0x26 etapas 2 y 3.
- **BP 0x27 IREF**: por etapa indirecta, mapa de textura (bits 6i..6i+2) y coordenada (6i+3..6i+5).
- **Raster channel 5/6** (TEV order, BP 0x28-0x2F): bump alpha y bump alpha normalizado, que hoy
  lanzan `GxError`.

### La clave y las constantes (`src/core/gc/gx/pixel_key.hpp/.cpp`)

Como el uid de Dolphin (`GetPixelShaderUid`):

- `PixelShaderKey` gana `ind_stages` (GENMODE), y por etapa indirecta `i < ind_stages` usada por
  alguna etapa TEV activa (`IsActive`: `bs` o `matrix_index` distintos de cero): su mapa y su
  coordenada (la coordenada que no es menor que `texgens` lee la 0, la peculiaridad de Dolphin).
- `TevStageKey` gana `indirect` (BP 0x10 + n, 21 bits) y guarda `texcoord` siempre (ya no solo
  cuando muestrea), porque el wrap y la suma con la etapa anterior usan la coordenada de cada
  etapa aunque no muestree.
- `ras` admite 5 y 6.
- `PixelConstants` gana `ind_scale[2]` (ss0, ts0, ss1, ts1 de 0x25 y 0x26) e `ind_matrix[6]`
  (filas `ma mc me 17-escala` y `mb md mf 17-escala` de cada matriz), en ese orden al final del
  búfer, filas de 16 bytes (320 → 448 bytes).
- Siguen lanzando `GxError`: `matrix_id` 3 (inválido) y `matrix_index` off con `matrix_id`
  distinto de 0 (los `ASSERT` de Dolphin), los canales de rasterizado 2-4. Solo para etapas TEV en
  uso; los comandos indirectos de etapas no usadas no se miran.

### El sombreador (`src/core/gc/gx_d3d11/hlsl_gen.cpp`)

Port de `GeneratePixelShaderCode`/`WriteStage`:

1. Antes de las etapas: `fixpoint_uv0 = int2(0, 0)` si no hay texgens; luego, por cada etapa
   indirecta usada, `tempcoord = fixpoint_uv[coord] >> ind_scale` e
   `iindtex_i = sample_texture(mapa, tempcoord).abg` (x = alfa, y = azul, z = verde).
2. En cada etapa TEV, siempre (como Dolphin: con BP 0x10 + n = 0 equivale al código actual):
   - si la etapa indirecta existe (`bt < ind_stages`) y `bs` no es off:
     `alphabump = (iindtex.{x,y,z} << {0,5,4,3}[fmt]) & 248`;
   - si existe y hay matriz: `crd = iindtex >> {0,3,4,5}[fmt]`, sesgo `-128` (ITF_8) o `+1` en los
     componentes S/T/U pedidos; estática: `(dot(fila0, crd), dot(fila1, crd)) >> 3`; dinámica S/T:
     `(fixpoint_uv * crd.xx o crd.yy) >> 8`; luego `>> w` si `w >= 0`, si no `<< -w`
     (`w = 17 - escala`); sin matriz, `int2(0, 0)`;
   - wrap de la coordenada normal de la etapa: off, `& ((256 >> (sw - 1)) << 7) - 1`, o 0;
   - `tevcoord = wrapped + trans`, o `+=` con `fb_addprev`; desbordamiento de s24
     (`(tevcoord << 8) >> 8`);
   - si la etapa muestrea, lee su mapa en `tevcoord`.
3. Canal de rasterizado 5: `alphabump` en los cuatro canales; 6: `alphabump | alphabump >> 5`.

### Texturas enlazadas

`TextureCache::bind_draw_textures` enlaza hoy los mapas de las etapas que muestrean y solo si hay
texgens. Pasa a enlazar los mapas que la clave usa: los de las etapas que muestrean y los de las
etapas indirectas en uso (estas aunque no haya texgens, como Dolphin, que las lee en (0, 0)).

### Desviaciones (compartidas con Dolphin)

- `lb_utclod`: el LOD sale de las coordenadas finales (Dolphin no lo implementa). Se acepta sin
  efecto, con comentario.
- Etapa TEV que referencia una etapa indirecta inexistente: sin desplazamiento ni bump alpha; el
  wrap y la suma con la anterior sí se aplican.
- `alphabump` conserva su valor entre etapas cuando una etapa no lo escribe (el "TODO" de Dolphin).

## Validación

- `tests/gc/test_pixel_key.cpp`: la clave guarda los comandos indirectos, las etapas indirectas
  en uso con su mapa y coordenada (y no las que no se usan); las constantes decodifican matrices
  con signo y la escala (incluido el bit ignorado de la columna C); `matrix_id` inválido lanza;
  bump alpha ya no lanza. Se quitan los casos que hoy esperan `GxError` por BP 0x10 y por bump
  alpha.
- `tests/gc_d3d11/test_d3d11_indirect.cpp` (WARP, exacto): una textura de coordenadas (cada texel
  codifica su x, y) muestreada con coordenadas desplazadas por una textura indirecta conocida;
  el valor esperado sale de un modelo en C++ de la aritmética de Dolphin. Casos: matriz estática
  con ITF_8 y sesgo, escala positiva y negativa (desplazamiento a la izquierda), dinámica S y T,
  escala de coordenada indirecta, wrap 256 y 0, suma con la etapa anterior, bump alpha (ITF_5 y
  normalizado), etapa indirecta inexistente.
- `every generated shader compiles` amplía su barrido aleatorio con configuraciones indirectas.
- MKDD: la meta 1, con el registro en `docs/progress/` (anexo al de la pantalla de título o
  nuevo) y capturas en `build/gc/indirect/`.
- `ctest --preset debug` 13/13 en primer plano, y Release `/W4` limpio.

## Lo que queda al constructor

- Los nombres exactos de los campos de la clave y cómo se mezclan en el hash.
- Cómo se construyen las texturas de las pruebas WARP y qué píxeles se comprueban.
- Si MKDD pide algo más entre los campos 4291 y 5400 (otro registro sin implementar), resolverlo
  igual que en la Tarea 7 del GX: comportamiento de Dolphin citado, con su prueba, anotado en el
  registro de progreso.
