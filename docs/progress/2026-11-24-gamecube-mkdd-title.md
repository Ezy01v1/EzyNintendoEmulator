# GameCube, subproyecto 2: MKDD hasta la pantalla de título (registro de progreso)

Registro del subproyecto 2 (GX en Direct3D 11, diseño
`docs/superpowers/specs/2026-11-24-gamecube-gx-design.md`). Cada tarea anota aquí qué muestra
el runner con Mario Kart: Double Dash!! (MKDD); la Tarea 7 lo continúa hasta la pantalla de
título. Las capturas quedan en `build/gc/` (fuera del repositorio).

## Tarea 2: backend, dispositivo D3D11 y copia del EFB al XFB (2026-11-28)

- Comando: `ezy_gc_runner "<MKDD>.nkit.iso" --fields 200 --screenshot build/gc/gx_t2.bmp --gx-warp`
  (Release).
- Resultado: sale con código 0 en 43,9 s. 198 de 200 campos tienen datos en el FIFO (campos
  3-200), con unas 3 primitivas y 12 vértices por campo. Ningún `GxError` ni `BackendError`:
  todas las copias del EFB pasan por el EFB de Direct3D 11 (WARP) y se leen de vuelta a la RAM.
- Captura `build/gc/gx_t2.bmp`, 608x448: **toda negra** (los 272.384 píxeles son RGB 0,0,0).
  Es lo esperado: todavía no se dibuja nada (el sumidero de dibujo se conecta en la Tarea 3, con
  la transformación), así que el XFB muestra un EFB que solo tiene borrados a negro.

## Tarea 3: transformación, primitivas, recorte y profundidad (2026-12-02)

- Pasaron las 13 suites Debug, incluida la prueba WARP que comprueba el valor exacto de la
  profundidad reemplazada y que después se pueda dibujar un cuadrilátero más cercano.
- El runner se ejecutó en Release con
  `ezy_gc_runner "<MKDD>.nkit.iso" --gx-warp --fields 400 --screenshot build/gc/gx_t3_verified.bmp`.
- El juego completó los 400 campos sin paradas. Hubo 398 campos consecutivos con
  datos del FIFO e interrupción del VI (3–400). En el campo 400, el FIFO recibió
  298 primitivas y 1.618 vértices.
- La primera captura era negra. El juego dibuja un cuadrilátero al comienzo de la escena con
  Z-texture U24 en modo reemplazo y una textura RGBA8 de profundidad uniforme. Sin ese
  reemplazo, el cuadrilátero escribía la profundidad cercana y ocultaba la geometría siguiente.
  Se implementó el reemplazo constante a partir del último muestreo activo y el sesgo de BP.
  [Referencia de profundidad en Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/VideoCommon/PixelShaderGen.cpp#L974-L1005)
- En la nueva captura del XFB (608×448) se ven Lakitu, la nube y el semáforo, con 16.377
  píxeles no negros. El color sigue saliendo del canal 0. Las texturas de color, la profundidad
  por píxel y la combinación TEV corresponden a las tareas 4 y 5.

## Tarea 4: texturas, paletas y mipmaps (2026-12-02)

- El GX decodifica las texturas directas, indexadas y CMPR. La caché compara el
  contenido de los niveles y de la paleta para recoger las escrituras en MEM1
  y las recargas de TLUT. [Referencia de formatos en Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/VideoCommon/TextureDecoder_Generic.cpp)
- Pasaron las 13 suites Debug después de repetir la de WARP, que comprueba los
  colores obtenidos con repetición, espejo, filtro lineal y selección de mipmap.
- MKDD se detuvo en el campo 271 al pedir mipmaps. Después de implementar su
  carga y selección en D3D11, completó 400 campos con WARP. Hubo 398 campos
  seguidos con datos del FIFO e interrupciones del VI.
- La captura `build/gc/gx_t4_verified.bmp` (608×448) muestra textura en Lakitu
  y en las tres luces del semáforo. El render provisional muestra la última
  muestra directa de textura, por lo que varias zonas quedan oscuras. La tarea
  5 incorpora el combinador TEV y la mezcla para calcular el color final.

## Tarea 5: TEV, prueba alfa, mezcla, niebla y formatos del EFB (2026-12-02)

- El pixel shader se genera en HLSL a partir de una clave (`PixelShaderKey`) que guarda solo
  lo que el shader lee: etapas TEV con aritmética entera, constantes K, tablas de swap,
  coordenadas de textura en punto fijo, prueba alfa, cuantización y dither de RGBA6, alfa de
  destino y niebla. Las constantes van en un cbuffer. Sigue la generación de Dolphin.
  [Referencia en Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/VideoCommon/PixelShaderGen.cpp)
- La mezcla porta `BlendingState::Generate`. Usa mezcla de doble fuente para el alfa de 8 bits,
  y las operaciones lógicas usan Direct3D 11.1 sobre una vista UINT del EFB.
- Lanzan `GxError` con su registro: texturas indirectas, zfreeze, niebla por rango, los
  canales de rasterizado 2–6 y los formatos del EFB de profundidad o YUV.
- Las pruebas WARP comprueban valores exactos contra una referencia en C++. Cubren
  modulación, suma, comparaciones, constantes K, muestreo proyectivo con swap, los cuatro
  modos lógicos de la prueba alfa, la mezcla, siete operaciones lógicas, el RGBA6 con su
  dither, y la compilación de 200 claves aleatorias.
- Pasaron las 13 suites Debug (149 casos de `ezy_gc_tests`, 15 de WARP). Release compila
  `ezyemu` y `ezy_gc_runner` sin advertencias con `/W4`.
- MKDD completó 400 campos con WARP sin ningún `GxError`. Hubo 398 campos seguidos con
  datos del FIFO e interrupción del VI, y 298 primitivas por campo desde el campo 300.
- La captura `build/gc/gx_t5_verified.bmp` (608×448) muestra a Lakitu con su color, la nube
  blanca con su cara y el semáforo con las tres luces, con iluminación y bordes suavizados por
  la transparencia. Las copias del EFB a textura son de la tarea 6.

## Tarea 6: copias del EFB a texturas (2026-12-02)

- Las copias a textura (BP 0x52 sin `copy_to_xfb`) se hacen en la CPU como el codificador
  EFB-a-RAM de Dolphin. Leen el EFB con `read_color` o `read_depth`, muestrean cada texel y
  lo escriben en MEM1 en el formato con bloques de la textura. La caché de texturas recoge la
  copia porque compara el contenido de MEM1.
  [Referencia en Dolphin](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/VideoCommon/TextureConversionShader.cpp)
- Soporta los 13 formatos de copia (R4, R8, RA4, RA8, RGB565, RGB5A3, RGBA8, A8, G8, B8, RG8,
  GB8), con la conversión de cada formato del EFB (RGB8, RGBA6, RGB565 y profundidad Z24),
  el filtro de copia de tres filas, gamma, intensidad (YUV), el filtro 2×2 de media escala y
  el recorte vertical con `clamp_top` y `clamp_bottom`. Un stride 0 no copia nada.
- Lanzan `GxError` con su registro los formatos de copia 0xD a 0xF, las copias de formatos del
  EFB distintos de RGB8, RGBA6, RGB565 o Z24, y una copia que se saldría de MEM1. En este
  último caso, Dolphin registra el error y omite la copia.
- Las pruebas comprueban los bytes de cada formato en su dirección dentro del bloque, el
  filtro de copia y su desbordamiento, gamma, intensidad, profundidad y media escala. Con WARP
  se dibuja, se copia por registros y se vuelve a dibujar con la copia como textura. Otra
  prueba copia la profundidad.
- Pasaron las 13 suites Debug (153 casos de `ezy_gc_tests`, 17 de WARP). Release compila
  `ezyemu` y `ezy_gc_runner` sin advertencias con `/W4`.
- MKDD completó 400 campos con WARP sin ningún `GxError`. La captura
  `build/gc/gx_t6_verified.bmp` muestra lo mismo que la de la tarea 5. La tarea 7 lleva el
  juego hasta la pantalla de título.

## Tarea 7: MKDD llega a su pantalla de título (2026-12-02)

- No hubo que corregir nada nuevo: con las tareas 1 a 6, MKDD llega a la pantalla de título
  en WARP sin detenerse. El runner tiene una opción nueva, `--screenshot-every N`, que guarda
  una captura cada N campos (`<salida>_<campo>.bmp`) para ver la secuencia completa en una
  sola corrida.
- La secuencia, con una captura cada 100 o 150 campos (60 campos por segundo):
  - Campo 100: el logo de Nintendo, rojo sobre negro.
  - Campo 200: el logo de Dolby Surround Pro Logic II.
  - Campos 300 a 600: la pantalla de carga, Lakitu en su nube con el semáforo.
  - Campos 700 a 3000: la intro del juego, renderizada en tiempo real. Pasa por Luigi
    Circuit, Mushroom Bridge, Dry Dry Desert, Baby Park, DK Mountain, Dino Dino Jungle,
    Wario Colosseum y otros circuitos, con karts, personajes, ítems, texturas, transparencias
    y efectos de fuego y polvo.
  - Campos 3150 a 3300: el logo de Mario Kart aparece sobre un fondo blanco con su reflejo.
  - Desde el campo 3450: **la pantalla de título**. El logo "Mario Kart Double Dash!!" está
    arriba, con los personajes en sus karts de fondo (Mario y Luigi al centro, Bowser, Peach y
    Yoshi a los lados). "PRESS START" parpadea desde el campo 3600 y "© 2003 Nintendo" está
    abajo. La captura es `build/gc/mkdd_title_3600.bmp` (608×448).
- Si nadie pulsa Start, el título pasa a la demo de una carrera. Primero muestra la pantalla
  de carga y luego, en el campo 4291, la carrera usa texturas indirectas (BP 0x10, etapa TEV
  0). Ahí se detiene con `GxError`, porque las texturas indirectas aún no están
  implementadas. Es el primer pendiente después del título.
- Pasaron las 13 suites Debug. Release compila `ezyemu` y `ezy_gc_runner` sin advertencias
  con `/W4`.
