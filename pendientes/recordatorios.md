# Recordatorios / contexto entre sesiones

Este archivo es la memoria compartida del proyecto entre PCs y cuentas de Claude.
**Claude: léelo al empezar cada sesión y actualízalo al terminar** (qué se hizo, qué quedó pendiente).
Responder siempre en español; código, commits y PRs en inglés.

_Última actualización: 2026-12-31_

> **Perfil actualizado y SHADE (2026-11-15): nuevo atajo descartado.**
> Con rectángulos constantes ya activos: 8258 muestras, 0 errores de captura;
> combinador y ecuación ~11,02 % de muestras. La atribución por triángulo revela
> el mismo combinador SHADE en 800 triángulos/15,36 M de píxeles, pero la mitad
> tienen sombreado variable. Se probó devolver SHADE con saturación de 9 bits y
> avance de ruido preservado; excluidos chroma key y dos ciclos.
> Seis parejas: favorable 3/6, mediana CPU +0,86 %, peor regresión 13,33 %;
> primer lote +2,74 %, complementario -2,30 %. No hay ganancia repetible:
> atajo retirado, mejora de rectángulos **conservada**. Doce imágenes y estados
> completos de carrera idénticos. Quedan las pruebas (N64 206/65381 por modo),
> el perfil y los contadores opcionales de atribución por opcode/gradientes.
> Informe: `docs/performance/2026-11-15-n64-shade-only.md`.
> Próximo paso: mejorar controles de medición (evaluar parejas fijadas al mismo
> núcleo) antes de repetir microoptimizaciones con ganancias pequeñas y variables.
> Cierre: contadores OFF; siete suites aprobadas con combinador restaurado;
> runner/frontend Release reconstruidos y arranque a 120 con imagen/estado idénticos.

> **Mejora conservada (2026-11-15): rectángulos planos de color constante.**
> La medición conjunta identifica 200 rectángulos con 15.248.200 píxeles sin
> lectura de framebuffer/profundidad ni dither. Se evalúa el primer píxel con
> el escritor original y se replica su resultado cuando bordes enteros y modos
> garantizan que todos serán idénticos. Alfa aleatorio, dither, profundidad,
> lectura de memoria y bordes fraccionarios conservan la ruta general.
> Seis parejas sin contadores: mejora CPU 5/6, mediana **5,28 %**; medianas de
> lote +4,42 % y +6,15 %, complementario 3/3 favorable. Hay una regresión de
> 3,63 % y ruido en el primer lote; no presentar el mejor +17,14 % como típico.
> Doce imágenes y doce estados completos de carrera idénticos. Contadores
> opcionales ampliados a modos conjuntos, primitiva, bordes y píxeles replicados.
> Nuevas pruebas: N64 204 casos / 64330 comprobaciones por modo; siete suites
> pasan. Intérprete y RDP síncrono siguen predeterminados. Informe:
> `docs/performance/2026-11-15-n64-constant-rectangle.md`.
> Siguiente paso: actualizar el perfil con esta mejora antes de elegir otro
> objetivo; no extrapolar frecuencias ni porcentajes de lotes anteriores.
> Cierre: contadores OFF; runner/frontend Release reconstruidos; siete suites
> pasan. Systemtest conserva 2984/3721 (737 fallos conocidos) y continuación
> cruzada intérprete/síncrono → JIT/hilo a 1900+120 aprobada, estado e imagen iguales.

> **Especialización del blender (2026-11-15): dos variantes descartadas.**
> Despacho por primitiva de un ciclo/RGBA5551/P=pixel: llamada indirecta por
> píxel empeora las tres parejas, mediana CPU -2,49 %. Variante de llamadas
> directas mediante plantillas de los bucles: seis parejas en dos órdenes,
> mejora 3/6, mediana +0,45 %, regresión máxima 5,65 %; no confirma ganancia.
> Las 18 imágenes y los 18 estados completos de carrera son idénticos.
> Ambas variantes pasan las siete suites (N64 202/62774 por modo), pero se
> retiraron las modificaciones de producción. Intérprete/RDP síncrono y
> contadores OFF siguen como antes. Informe:
> `docs/performance/2026-11-15-n64-blender-dispatch.md`.
> Próximo paso: medir modos conjuntos y tipo de primitiva (rectángulos planos
> incluidos) para buscar trabajo aritmético/de memoria evitable; no repetir
> estas variantes de despacho sin evidencia nueva.
> Cierre: Debug reconstruido y siete suites aprobadas con la ruta restaurada;
> runner/frontend Release reconstruidos, imagen/estado a 120 idénticos.

> **Medición RDP (2026-11-14): frecuencias reales de la carrera MK64.**
> Contadores opcionales `EZY_N64_RDP_COUNTERS` (OFF por defecto): campos
> 1500–1900, intérprete y RDP síncrono. 50.536.845 intentos de píxel, todos de
> un ciclo/RGBA5551; 19.810.425 muestras de textura, todas filtradas (88,72 %
> RGBA16, 11,28 % CI8). Tras rechazos, force blend 64,50 % y bypass 34,61 %;
> la entrada P final siempre es pixel. Imagen y estado completos idénticos a
> la referencia. No hay nueva optimización ni ganancia de velocidad afirmada.
> Próxima hipótesis: despacho de una ruta común del blender de un ciclo desde
> la primitiva, comprobando código generado y parejas sin contadores. No repetir
> las cachés del combinador ni los experimentos ya descartados.
> El runner rechaza medir contadores con RDP en hilo; el script de parejas
> rechaza sus tiempos. Informe: `docs/performance/2026-11-14-n64-rdp-frequency.md`.
> Cierre: contadores OFF, Debug y siete suites aprobadas (N64 202/62774 por modo),
> runner/frontend Release reconstruidos; imagen y estado a 120 campos idénticos.

> **Última revisión (2026-11-12): dos candidatos RDP adicionales descartados.**
> Sustituir las divisiones RGB del mezclador por recíprocos exactos empeoró la
> mediana CPU 3,58 %; compartir la decodificación entre taps de textura filtrada
> empeoró la mediana 1,08 %. Los 12 estados completos e imágenes coincidieron.
> Ambas modificaciones de producción se retiraron; el core sigue en `70e5e64`.
> Informe: `docs/performance/2026-11-12-n64-pixel-texture.md`. Próximo paso:
> medir frecuencias de modos y ramas reales del RDP para escoger una ruta con
> coste evitable, antes de probar otra microoptimización.
> Verificación final: siete suites aprobadas, N64 202 casos / 62774 comprobaciones
> por modo; runner y frontend Release reconstruidos, estado MK64 a 120 idéntico.
>
> **Última revisión (2026-11-12): precodificación del combinador descartada.**
> Precargar selectores, colores, clave y K4/K5 al cambiar órdenes del RDP fue
> correcto (seis imágenes y estados completos idénticos), pero empeoró CPU en
> dos de tres parejas: -4,50 %, +0,27 %, -2,15 % de reducción; mediana -2,15 %.
> Se restauró el código de producción de `70e5e64`. Quedan pruebas de cambios
> sucesivos de selectores, colores, clave, conversión y LOD. Siete suites pasan
> con el core restaurado: N64 202 casos / 62774 comprobaciones por modo. Runner y
> frontend Release reconstruidos; estado a 120 idéntico a la referencia. Informe:
> `docs/performance/2026-11-12-n64-combiner-predecode.md`.
> **Perfil previo:** escritura de píxeles opacos ~8,23 % de muestras exclusivas,
> muestreo de textura ~5,62 %. Mantener el mismo método de parejas y hashes
> completos; no repetir esta caché sin evidencia nueva.
>
> **Última revisión (2026-11-12): dos experimentos del combinador descartados.**
> Tabla de entradas: CPU favorable 4/6 parejas, mediana de reducción 0,94 %.
> Productos nulos: 4/6, mediana 0,86 %, con regresiones hasta 7,32 %. Ambos
> correctos pero sin ganancia consistente; no repetirlos. Los 24 estados completos
> e imágenes de carrera son idénticos. Se restauró el renderizador de `70e5e64`;
> quedan pruebas de selectores y `benchmark-race.ps1 -Reverse`. Compilación final
> Debug + siete suites en verde: N64 200 casos / 62762 comprobaciones por modo.
> Runner/frontend Release recompilados y estado final idéntico a la referencia.
> Informe: `docs/performance/2026-11-12-n64-combiner.md`.
>
> **Mejora previa conservada, rama `codex/n64-rsp-jit`: carrera de MK64 y RDP.**
> Medición real del tramo 1500–1900 con `--benchmark` (arranque excluido): el JIT
> no gana de forma consistente. El perfil señaló el RDP y su mapa de bits DZ.
> Se reemplazó por acceso directo de 4 MiB, manteniendo el formato sparse v11.
> Tres parejas alternadas mejoran CPU en 13,1–15,2 % (mediana 13,61 %); velocidad
> mediana **22,91 → 26,53 campos/s**, con imágenes y estados completos idénticos.
> Suite completa 7/7; cada combinación N64 pasa 197 casos / 62488 comprobaciones.
> Continuidad cruzada intérprete/JIT y RDP síncrono/en hilo pasa a 1900+120 campos.
> Informe: `docs/performance/2026-11-12-n64-race.md`; reproducción:
> `tools/n64_runner/README.md` y `benchmark-race.ps1`.
>
> **Siguiente experimento:** escritura de píxeles y texturas del RDP. En el
> perfil posterior de carrera: RDP ~35,7 %, RSP ~29,4 %, CPU ~16,5 %; mapas y
> `RtlAllocateHeap` ya no aparecen. Son muestras exclusivas aproximadas, no tiempos
> inclusivos ni prueba de una futura ganancia. Medir cada cambio en parejas, con
> intérprete y RDP síncrono, manteniendo la misma imagen y estado. No comparar
> tiempos entre lotes/PCs ni usar el tiempo de una ejecución perfilada como benchmark.
>
> **Experimentos ya evaluados:** VMADN/AVX2 correcto pero sin ganancia (CPU mediana
> +0,42 % intérprete / +1,86 % JIT); queda OFF. No ampliar a VMADM/VMADH sin medir
> primero un kernel mejor. Informe `docs/performance/2026-11-12-vmadn-validation.md`.
> Omitir entradas JIT no soportadas también se descartó, sin mejora consistente:
> `docs/performance/2026-11-11-rsp-execution.md`. No repetir ese ajuste.
> La caché de traducciones y las transferencias vectoriales nativas ya están hechas;
> detalles en `docs/performance/2026-11-11-rsp-vector-memory.md`.
>
> Mantener intérprete y RDP síncrono predeterminados; JIT y RDP en hilo siguen
> experimentales. No fusionar a main sin demostrar una ganancia consistente.
> La ROM histórica systemtest está en esta PC y la nueva ejecución con JIT/AVX2=OFF
> conserva 2984/3721 (737 fallos conocidos), sin regresiones tras el cambio del RDP.
> Una sola compilación o prueba pesada a la vez, sin Debug/Release en paralelo.

## Estado actual

- **GBA**: core terminado (keypad IRQ, RTC, open bus, prefetch, save states). PR #1 a `main`.
- **GB/GBC**: mergeado en `main` (PR #2). Pasa cgb-acid2, dmg-acid2, Blargg cpu_instrs/instr_timing, Mooneye boot_regs-cgb.
- **Precisión GB**: PPU pixel-FIFO, OAM DMA, retraso de TIMA, timing de interrupciones (PR #3, mergeado). Mooneye 54 → 80 por modelo.
- Specs y planes de diseño: `docs/superpowers/specs` y `docs/superpowers/plans`.
- `roms/pokemon-silver.gbc` arranca y llega a la intro de Oak.
- **N64**: CPU, RSP y RDP completos en `main` (PRs #6–#14). n64-systemtest 2984/3721.
  **Mario Kart 64 llega a la pantalla de título** y se puede abrir en `ezyemu` con teclado o gamepad,
  pero va a ~22 % de la velocidad real (~13 cuadros de video por segundo de 60). Falta velocidad.

## Pendientes (en este orden, antes de empezar N64)

1. [x] **Optimizar rendimiento GB**: hecho (PR #4, mergeado). El PPU salta los dots sin eventos
       de los modos 0/1/2. Pokémon Silver: 24 % → 12 % de un núcleo (medido en la PC con Build Tools).
2. [x] **ROMs Mooneye que fallan**: `vblank_stat_intr-C` (PR #4); `hblank_ly_scx_timing-GS`,
       `lcdon_timing-GS` y `lcdon_write_timing-GS` con la recalibración del PPU (PR #5,
       mergeado). Mooneye 84/115. Lo que falla ya no es de timing: arranque de
       otros modelos, `unused_hwio`, MBC2 y MBC1 multicart. Detalles en `roms/README.md`.
3. [ ] **Probar Pokémon Silver a fondo**: guardado en el juego, RTC día/noche, glitches gráficos.
       La intro se ve bien en `ezy_gb_runner --screenshot`; falta jugarlo en `ezyemu` (necesita al usuario).
4. [ ] **GBA: probar juegos comerciales**. Hay que copiar dumps `.gba` propios a `roms/` (ignorado por git).
       Pokémon Emerald sirve para probar el RTC. Usar `ezy_gba_runner --screenshot`.
5. [x] (Opcional) La ventana VRAM del debugger se encima con la ventana Screen (posición fija).
       Ya resuelto en `f82824b`: VRAM va en y=410, debajo de Screen (y=10..400).

## Nintendo 64 (en curso)

Plan en 4 subproyectos (spec y plan en `docs/superpowers/`): 1 CPU+memoria+arranque+video,
2 RSP, 3 RDP, 4 juegos (audio, guardado, rendimiento).

- [x] **Subproyecto 1** (PR #6, mergeado): VR4300 (COP0, TLB, FPU), bus, PI/SI/VI/AI/MI, PIF y
      arranque HLE con el IPL3 real, frontend (`.z64/.v64/.n64`) y `ezy_n64_runner`.
      PeterLemon 91/94, n64-systemtest base 2659/3721 (lo que falla está en `roms/README.md`).
- [ ] Pendientes del subproyecto 1 que siguen abiertos: FPU en modo FR=0 con índices impares y
      aritmética aleatorizada, escrituras de 8/16 bits a memoria del RCP, PI write latch, RE, MI repeat.
- [x] **Subproyecto 2: RSP**.
  - [x] Núcleo escalar y DMA de SP. Un programa cargado por DMA ejecuta hasta `BREAK` y puede
        interrumpir al VR4300. Pasan las pruebas escalares, de registros SP y de DMA de
        `n64-systemtest` (base 2824/3721). El timing de ejecución y DMA es aproximado.
  - [x] Unidad vectorial (COP2, acumulador de 48 bits por carril, banderas, recíproco y accesos
        vectoriales). Pasan todos los casos vectoriales de la ROM base (2977/3721 en total).
- [x] **Subproyecto 3: RDP** (PRs #7–#13, mergeados).
  - [x] Interfaz DPC y listas desde RDRAM o DMEM, relleno de rectángulos con recorte e
        interrupción de `Sync Full`. Pasan los siete casos básicos del RDP en `n64-systemtest`
        (2984/3721 en total).
  - [x] Triángulos planos sin textura en modo `FILL` (`0x08`). Se validaron las dos orientaciones
        del borde mayor, el recorte y la reanudación de un comando partido.
  - [x] Triángulos de color sólido en modo de un ciclo. Ruta opaca para RGBA5551/RGBA8888,
        ocho muestras de cobertura y tramado RGB por matriz.
  - [x] Carga RGBA5551 en TMEM con `Load Tile` y `Load Block`, y rectángulos texturizados
        en modo `COPY` con transparencia por alfa.
  - [x] Texturas CI4 y CI8 con `Load TLUT` en modo `COPY`. La paleta se guarda en TMEM y
        se restaura junto al resto del estado del RDP.
  - [x] Rectángulos opacos de un ciclo con muestreo puntual de RGBA5551, CI4 y CI8.
        Color directo o modulado por el color primitivo, con recorte y cobertura subpíxel.
  - [x] Filtrado de tres muestras en rectángulos opacos de un ciclo para RGBA5551, CI4 y CI8.
        Promedio de cuatro texeles en el centro con `G_TF_AVERAGE`.
  - [x] Triángulos opacos texturizados (`0x0A`) de un ciclo con interpolación afín, muestreo
        puntual y filtrado de tres muestras. Los estados guardados conservan el comando parcial.
  - [x] Corrección de perspectiva en triángulos opacos de un ciclo mediante S, T y W.
        La división usa el recíproco cuantizado del RDP antes de aplicar el muestreo.
  - [x] Triángulos con sombreado Gouraud (`0x0C`) de un ciclo: color por vértice interpolado,
        con saturación de 9 bits, cuando el combinador elige shade como color.
  - [x] Z-buffer en triángulos (`0x09/0x0B/0x0D/0x0F`) y profundidad primitiva: modo opaco,
        Z de 18 bits comprimido a 14. Estados guardados versión 9.
  - [x] Z: rangos DZ, bits ocultos de DZ y modos transparente/interpenetrante/decal.
  - [x] Blender de un ciclo: lectura de memoria (`image_read`), `force_blend`, mezcla en bordes
        sin desbordar cobertura, P/A/M/B completos y destinos de cobertura clamp/wrap/zap/save.
  - [x] Blender: `cvg_x_alpha`, `alpha_cvg_sel` y `alpha_compare` (umbral fijo y aleatorio).
  - [x] Triángulos con sombreado y textura (`0x0E/0x0F`): TEXEL0 × SHADE en el combinador.
  - [x] Combinador general de un ciclo: (A−B)·C+D en RGB y alfa con texel (incluido su alfa),
        shade, primitivo, entorno y constantes; el blender usa el alfa combinado y selecciona P.
  - [x] Modo de dos ciclos: el ciclo 0 del combinador alimenta COMBINED, TEXEL1 lee el tile siguiente
        y el blender mezcla dos veces (el primer ciclo sin dividir, p. ej. niebla).
  - [x] Combinador: ruido, chroma key, K4/K5, fracciones de LOD y TEXEL1 del ciclo 1 (pixel siguiente).
  - [x] Mipmapping (LOD) en triángulos y rectángulos, con texturas sharpen y detail.
  - [x] `Fill Rectangle` en modos de 1 y 2 ciclos pasa por combinador y blender (fundidos de MK64).
  - [ ] Detalles menores del RDP: shift del blender en modo interpenetrante, bits ocultos de
        cobertura en RGBA5551 (se asumen en 3) y de escrituras de la CPU, K0–K3 (YUV).

## Subproyecto 4: velocidad N64 (siguiente)

Medido con Mario Kart 64 (Release, `ezy_n64_runner --screenshot ... 300`): **~23 s para 300 cuadros**
(a velocidad real serían 5 s). Perfil por función (muestreador temporal, ya quitado):
CPU ~40 % (incluye el trabajo fijo por instrucción en `Vr4300::step`), RSP ~22 %, RDP ~12 %,
planificador ~12 %. Ya hecho (PR #14): LTO + PDB en Release, próximo evento en caché, frontend con
máx. 2 cuadros por dibujo. Probado y **descartado**: correr el RSP por lotes con retraso
(no aceleró y colgó una prueba).

Meta: 60 cuadros de video por segundo (100 % de velocidad); MK64 se vería a sus 30 fps originales.
Medir con MK64 después de cada cambio y mantener n64-systemtest en 2984/3721.

- [ ] **Etapa 1: afinar el intérprete** (meta ~25–30 cuadros/s):
  - [x] CPU (rama `n64/cpu-decode-cache`): **el 91 % de las instrucciones de MK64 eran el bucle
        ocioso de libultra** (`b .` + `nop` en 0x5B8). Ahora se salta hasta el próximo evento o
        Compare, exacto al ciclo. Además: RDRAM directo en load/store, vía rápida del RSP en el
        planificador, COP0 en línea. MK64 300 cuadros: 20,1 s → ~15,5 s, imagen idéntica.
        Una caché de decodificación **no** sirve: decodificar MIPS es barato (medido).
  - [x] Bucle ocioso mientras el RSP trabaja: RSP, RDP y DMA de SP corren en lote durante la
        espera (sus manejadores no leen `now()`; AI sí, por eso corta el lote). Se corta en el primer
        evento que deja una interrupción pendiente y la CPU retoma en ese ciclo con la paridad
        correcta (salto o `nop`). MK64 300 cuadros: ~15,5 s → **~9 s** (2,2× desde 20,1), imagen idéntica.
  - Perfilador: `prof.cpp` (muestrea el RIP cada 1 ms y resuelve con el PDB); no está en el repo.
  - [x] RSP vectorial: cada opcode es una plantilla (`run_lanes<op>`) despachada por tabla; sin
        `switch` por carril. MK64 ~9 s → ~7,9 s. Cada op pesa ahora ~1,5 %: SSE a mano no vale la pena.
  - [x] RSP con reloj local (`RspRegs::run`): corre tramos sin pasar por el planificador en cada
        instrucción; relee `others_bound()` porque el propio RSP agenda DMA/RDP. MK64 ~7,9 s → ~7,3 s.
  - [x] Ruta rápida de profundidad del RDP: los píxeles transparentes y los opacos con overflow
        o profundidad máxima evitan consultar DZ cuando no afecta al resultado. En esta PC,
        dos pares de pruebas Release de 300 cuadros: CPU media 15,656 s → 15,164 s (~3 % menos);
        tiempo real medio 19,706 s → 19,491 s, con variación entre ejecuciones. Imagen final idéntica.
        Sigue lejos del tiempo real; no confundir estas mediciones con las de la otra PC.
  - [x] RDP en otro hilo, **experimental** en `codex/n64-threaded-rdp`: FIFO, captura de
        comandos por valor y barreras de RDRAM por página, también en CPU directa, DMA y VI.
        `Sync Full` y estados v11 conservados. 176/176 pruebas en cada modo; MK64 con imágenes
        idénticas a 120/300/600 cuadros y continuación de estado cruzada 300+120.
        Tres mediciones por modo: mediana síncrona **11,311 s**, hilo **12,961 s** por 300 cuadros
        (**14,6 % más lento**); CPU mediana 10,281 s vs 14,031 s, incluyendo ambos hilos.
        No cumplió el umbral de mejora del 10 %: frontend y core siguen síncronos por defecto.
        Runner: `--rdp-threaded`, `--rdp-sync`, `--state-check 300`.
        Diseño y plan en `docs/superpowers/`, con fecha 2026-11-10. No repetir esta implementación
        como pendiente ni confundir estas mediciones locales con las de otra PC u otro momento.
- [ ] **Etapa 2: decidir según lo medido**:
  - Perfil local actualizado: `execute_scalar` 11,7 %, bucle RSP 6,7 %, memoria vectorial
    5,9 %, ALU vectorial 5,7 %, más operaciones por carril. **JIT del RSP implementado**
    y validado localmente, con AsmJit fijado por SHA, invalidación y presupuesto exacto.
    El intérprete sigue predeterminado. La primera entrega del JIT fue 4,10 veces
    más lenta por compilaciones. La caché de traducciones idénticas ya está hecha
    (2026-11-11): reduce las compilaciones a 1.316, pero no demuestra mejora global
    frente al intérprete en tres pares fríos. Perfil posterior completado: RSP ~42 %
    de muestras, con código nativo ~6,3 %, entrada JIT ~3,3 % y thunk vectorial ~3,8 %.
    Omitir entradas no soportadas no mejoró de forma consistente y se retiró.
    Frecuencia vectorial medida: primer grupo nativo LBV/LSV/LLV/LDV y stores,
    con accesos agrupados y respaldo por bytes/helper. Conservado tras 12 procesos
    fríos: CPU favorable en 5/6 parejas, reducción mediana emparejada 8,77 % frente
    al JIT anterior; el tiempo real varía mucho. No demuestra mejora frente al
    intérprete. Siguiente: evaluar VMADN/VMADH/VMADM según coste; no repetir
    frecuencia, caché ni omisión de entradas como trabajo pendiente.
  - Experimentos descartados: `/Ob3` (+0,15 % mediano, no significativo) y despacho vectorial
    directo desde `run` (4,9 % más lento). Ambos revertidos; no repetirlos como mejoras.
  - Dynarec (JIT) MIPS → x86-64 para la CPU: alternativa futura que requiere perfil
    y medición de juego completo; no asumir un multiplicador de velocidad.
  - [x] HLE de los microcódigos gráficos F3DEX/F3DLX 0.95 (MK64): integrado el 2026-11-18 en
    `n64/gfx-hle-port`, apagado por defecto, +6 % en carrera. Ver bitácora 2026-11-18.
    - [x] Líneas sueltas del logo, texgen e iluminación corregidos (bitácora 2026-11-18 (3)).
    - [ ] Que el usuario juegue MK64 con `ezyemu ... --gfx-hle`; si va bien, activarlo por
      defecto en `ezyemu` y abrir el PR de `n64/gfx-hle-port`.
  - [x] Barreras por rango para los DMA del PI y del SI (antes drenaban todo el RDP): con HLE
    gráfico la carrera pasa de 44,5 a **51,6 campos/s** (+16 %). Ver bitácora 2026-11-18 (4).
  - [x] Comprobación de barreras más barata (`completed_seen_`): con HLE 51,9 → **53,8 campos/s**.
  - Ahora el límite es el hilo principal (la CPU emulada, ~65 % de sus muestras); el RDP en hilo
    tiene margen (~3,4 s de dibujo en 400 campos). Siguiente palanca grande: recompilador de CPU.
  - [x] Recompilador de CPU, Fases 1–3 (rama `n64/cpu-jit`, 2026-11-19): núcleo `ezy_jit` + entrada
    MIPS, activable con `--cpu-jit` (runner, ezyemu, tests). Idéntico al intérprete en MK64, Spider-Man,
    systemtest y 91 ROMs PeterLemon. Carrera con HLE: **55,7 → 62,9 campos/s** (+12,8 %, 5/5 pares;
    >60 = velocidad NTSC). Ver `docs/performance/2026-11-18-n64-cpu-jit.md`.
    - [ ] Que el usuario juegue MK64 con `ezyemu ... --gfx-hle --cpu-jit` (mando, F2/F4, reset); si va
      bien, decidir si se activa por defecto y abrir PR(s) de `n64/gfx-hle-port` y `n64/cpu-jit`.
    - [ ] Fase 4 (plan nuevo con brainstorming del usuario): el perfil del JIT da 47 % del hilo principal
      a compilar con `asmjit::x86::Compiler` (asignación de registros). Candidatos en orden: compilar
      más barato (Assembler con registros fijos, salidas compartidas), FPU nativa, enlace de bloques,
      caché de registros entre instrucciones. Al hacer FPU nativa: volver a meter CU1/FR en la clave
      con varias claves por dirección (Ruling R5).
      **Hecho en `n64/jit-smooth` (2026-11-21), sin sumar aún**: regla de entrada (sin compilar en PCs de
      reanudación dentro de bloques) + `x86::Assembler` con asignador lineal propio; Compiler borrado.
      MK64 carrera 1500-1900, mediana de 5 pares: **63,9 → 117,9 campos/s**, compilación de la carrera
      3495 → 303 ms (-91 %), compile por bloque 0,165 → 0,036 ms, AsmJit 2,95 % del perfil. Objetivos 2 y 3
      cumplidos; el 1 NO (quedan ~5 campos de compilación > 16,7 ms por ejecución, casi todos en los campos
      1510-1512, la carga inicial; max 85-94 ms). Ver `docs/performance/2026-11-21-n64-cpu-jit-smooth.md`.
      Nota de diseño para GC/Wii: con la regla de reanudación, tras una salida a mitad de bloque por MMIO
      (exit-before) o un ERET el resto del bloque corre en el intérprete; en GameCube (p. ej. escrituras al
      write-gather pipe) sería caro, así que la política futura debe permitir compilar en reanudaciones
      deterministas justo después de un kExitBefore; y el asignador necesitará clases de registros (GP/XMM)
      y slots de 16 bytes para la FPU.
      Siguiente:
      - [ ] El usuario prueba DK's Jungle Parkway (el puente) y responde si el tirón se repite en la
        segunda vuelta. Si guarda un estado con F2 ahí, el runner lo mide con
        `--load-state "E:/Rom nintendo/Mario Kart 64 (USA).ss1" --hold A` (antes/después, 600 campos).
      - [ ] PR de `n64/jit-smooth` (apilado sobre el PR #18 `n64/vi-output`).
      - [ ] Si hace falta, ronda siguiente: compilar en segundo plano o con presupuesto por campo (ver doc),
        luego FPU nativa.
    - Menores pendientes de la revisión: ver la lista en el mensaje final de la sesión 2026-11-19
      (SC sin LLbit, prueba RDP solo de fill, IR muerta tras likely nunca tomado, doble salida lenta).
    - Archivo suelto `E:\scratch_t10.txt` (fuera del repo) creado por un subagente: borrarlo a mano.
  - [x] Imagen de MK64 "cortada" (letreros tapados por la colina, valla sobre el letrero): el Z por píxel
    del RDP usaba z >> 10 en vez de z >> 13 y saturaba todo lo lejano; DZ ahora redondea hacia arriba.
    Comparado contra ares v148 (paraLLEl-RDP) en el mismo instante de la demo. Commit 73bc414.
  - [x] Filtro del VI (antialias + suavizado, lo que hace que el N64 real se vea
    suave; ezyemu muestra el framebuffer crudo) y la fila de basura en la última línea de la imagen.
    Referencia: ares en `E:\ProyectosProgramDisc4\ezynintendo
eferenciares-v148` (fuera del repo).
    - Hecho en la rama `n64/vi-output` (2026-11-21): ezyemu muestra `Vi::output()` por defecto
      (`--vi-raw` = framebuffer crudo), runner con `--vi-output`. Más parecido a ares en 6/6 pares.
      Coste de `output()`: 11,3 → **1,7 ms** por cuadro (meta del plan: < 2 ms, cumplida en un hilo).
      Ver `docs/performance/2026-11-19-n64-vi-output.md`. Revisión final del branch hecha.
    - [x] El usuario probó MK64 en ezyemu con filtro: "se ve bien". PRs abiertos y apilados (2026-11-21):
      #16 `n64/gfx-hle-port` → main, #17 `n64/cpu-jit` → `n64/gfx-hle-port`, #18 `n64/vi-output` → `n64/cpu-jit`.
      Fusionar en ese orden (al borrar la rama fusionada GitHub cambia la base del siguiente a main).
    - [x] Fila de basura en la última línea: solo está en el framebuffer crudo (`--vi-raw`); la salida
      del VI sigue V_VIDEO y la deja negra, como ares.
    - Menor (para después): en juegos entrelazados, si ezyemu dibuja un campo de cada dos, el campo
      tejido es viejo (mismo campo dos veces). MK64 no es entrelazado.
- [ ] Más adelante: RDP en la GPU (estilo parallel-RDP con compute shaders).
- Nota GameCube/Wii: necesitarán JIT y gráficos en la GPU desde el principio (diseñarlo así).

## GameCube (en curso, rama `gc/indirect`)

Diseño: `docs/superpowers/specs/2026-11-21-gamecube-base-design.md`. Subproyectos: 1 base y arranque →
2 GX en la GPU del host → 3 audio (DSP y AI) → 4 JIT de Gekko → 5 tarjeta de memoria, más juegos, Wii.

- [x] **Subproyecto 1: base y arranque de MKDD.** Gekko interpretado con pruebas, disco ISO/GCM (NKit leído
  directo), DOL y arranque HLE, PI/MI/VI/DI/SI/EXI/AI/DSP, FIFO gráfico sin dibujar, `ezy_gc_runner` y la
  consola en `ezyemu` (`.iso`/`.gcm` por ruta; mando de Xbox: A/B/X/Y/Start, RB = Z, gatillos = L/R
  analógicos, sticks = stick y stick C; teclado como en N64 más C/V = X/Y). **MKDD llega a su bucle
  principal**: 600+ campos seguidos con datos en el FIFO y la interrupción del VI, sin paradas (registro:
  `docs/progress/2026-11-21-gamecube-mkdd-boot.md`). El DSP es un HLE del protocolo de correos del
  microcódigo "Zelda" de JAudio (CRC 0x2FCDF1EC), sin mezclar audio. Fusionado en `main` mediante el PR #20.
- [x] **Subproyecto 2: GX en Direct3D 11.** Hito: la pantalla de título de MKDD se ve. Diseño y plan del
  2026-11-24 en `docs/superpowers/`. Las tareas 1 y 2 completaron el estado GX, la carga de vértices,
  el backend D3D11 y la copia del EFB al XFB. La tarea 3 incorpora transformación, iluminación,
  texgen, primitivas, recorte y profundidad. En el campo 400 de MKDD se ven Lakitu y el
  semáforo. La tarea 4 añadió texturas, paletas, caché y mipmaps. La tarea 5 añadió TEV,
  prueba alfa, mezcla, niebla y formatos del EFB. La tarea 6 añadió las copias del EFB a
  textura. **Tarea 7 hecha: MKDD llega a su pantalla de título en WARP** (campo ~3450, "PRESS
  START" desde el ~3600), tras los logos, la pantalla de carga y la intro. Revisión final de la
  rama hecha y corregida. Fusionado en `main` mediante el PR #21 (2026-12-02). Ver
  `docs/progress/2026-11-24-gamecube-mkdd-title.md`.
- [x] Confirmar la pantalla de título de MKDD en `ezyemu` con la GPU real. La compilación Release
  dibujó la intro y llegó a «PRESS START» con Direct3D 11 por hardware, a unos 3–4 campos/s.
- [x] **GX: texturas indirectas** (rama `gc/indirect`, diseño y plan del 2026-12-02 en
  `docs/superpowers/`). BP 0x10-0x1F, matrices (0x06-0x0E), escalas (0x25/0x26), IREF (0x27), wrap,
  suma con la etapa anterior y bump alpha, como `WriteStage` de Dolphin, con pruebas WARP exactas. La
  demo de carrera de MKDD (Waluigi Stadium) corre y se dibuja hasta el campo 5400 sin paradas. Ver
  `docs/progress/2026-12-02-gamecube-mkdd-indirect.md`. Falta integrar la rama en `main`.
- [x] MKDD en ezyemu con GPU real: Start abre el menú y permite elegir pista y conducir.
  Verificado con el teclado del frontend en contrarreloj de Peach Beach.
- [ ] Verificar Start, botones y ejes con un mando físico en ezyemu.
- [x] GX, caché de texturas: el hash se calcula al crear una textura. Las entradas existentes
  se validan comparando los bytes de todos los niveles y la paleta.
- [ ] GX, rendimiento (junto con el JIT): evaluar invalidación por escrituras en MEM1 para reducir
  las comparaciones de la caché, compilación síncrona de shaders, un draw por primitiva y
  codificación de las copias del EFB en la GPU.
- [ ] GX, menores de la revisión final (en el registro del plan): CMPR de 3 colores con `(a + b) / 2`,
  filtro de 3 filas también en la copia al XFB, cuantizar RGB565 en la copia al XFB, prioridad de
  subtract en la mezcla, detalles de la Z-texture, comentarios viejos.
- [ ] GX indirectas, menores de la revisión final: GENMODE con 5-7 etapas indirectas se acepta (lanzar o
  limitar a 4, y que el barrido de sombreadores lo pruebe con `pick(8)`), el backend arma un
  `std::string` por etapa en cada draw solo para un posible error, y `generate_pixel_shader` no
  rechaza claves que `make_pixel_key` nunca produce (etapa activa con `indirect[bt].used` falso).
- [ ] Subproyecto 3 (audio): mezclar de verdad en el HLE Zelda (VPB, AFC, reverberación) y reproducir el AI.
- Ojo: `ezy_gc_tests` en Debug tarda ~75 s de su límite de 120 s en ctest (la prueba de tiempos del VI
  sola ~56 s); poco margen para más pruebas largas de MKDD.
- Velocidad: el intérprete corre MKDD a ~0,47× (600 campos en ~2 min 10 s en Release); el JIT es el
  subproyecto 4.

## Roadmap

GBA (terminar pendientes) → **N64** → Nintendo DS → GameCube → Wii (empezada: tres juegos en marcha).
Wii U / Switch solo después, si vale la pena. **No** NES ni SNES.

## Cómo trabajar

- En la PC con solo Build Tools 2022 (sin Visual Studio completo), `cmake` no está en el PATH: viene en
  `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin`.
- ROMs de prueba: todas en `roms/` (de dónde salen: `roms/README.md`). Datos SingleStepTests:
  `git clone --depth 1 https://github.com/SingleStepTests/sm83.git testdata/sm83`.
- Uso varios PCs: el código se mueve solo por git (`git pull` al empezar, `git push` al terminar).
- Compilar solo con presets: `cmake --preset default` → `build/default`,
  `cmake --build --preset debug`, `ctest --preset debug`.
  Si CMake se queja de rutas, borrar `build/default` y reconfigurar.
- Runners para probar ROMs: `ezy_gb_runner --screenshot`, `ezy_gba_runner --screenshot`,
  `ezy_n64_runner <rom> --screenshot out.bmp <cuadros>` (usar el de `Release` para medir velocidad).
- Mario Kart 64 del usuario: `E:\Rom nintendo\Mario Kart 64 (USA).z64` (fuera del repo, no subir).
  En esta PC: `roms/Mario Kart 64 (USA).z64`, extraída del ZIP que dejó el usuario en la raíz.
  SHA-1: `579c48e211ae952530ffc8738709f078d5dd215e`, idéntico a la versión USA de
  https://github.com/n64decomp/mk64. La lentitud no se debe a una ROM corrupta.
  El ZIP de la raíz también es una ROM: no agregarlo a ningún commit.
  Abrirlo: `build\default\src\frontend\Release\ezyemu.exe "E:\Rom nintendo\Mario Kart 64 (USA).z64"`
  (después de `cmake --build --preset release`). Controles N64: Enter=Start, Z=A, X=B, Q=Z,
  A/S=L/R, IJKL=stick, flechas=cruceta, T/G/F/H=botones C; también gamepad.
- Las ROMs van en `roms/` y no se suben al repo.

## Bitácora

- 2026-11-05 — GBA terminado, PR #1. Se agregaron CMake presets.
- 2026-11-06 — GBC mergeado (PR #2). Pase de precisión GB mergeado (PR #3). Se crea esta carpeta.
- 2026-11-06 — Revisión de pendientes: el 5 (ventana VRAM) ya estaba resuelto en `f82824b`; se marca. 1–4 siguen abiertos.
- 2026-11-06 — PC con Build Tools: se instalan Build Tools y ROMs de prueba. Pendiente 1 hecho (24 % → 12 %), `vblank_stat_intr-C` arreglado. hblank_ly_scx y lcdon siguen abiertos. PR #4 mergeado.
- 2026-11-06 — Recalibración del PPU (LY 4 dots antes, bloqueos de bus anticipados, modo 3 de 172): pasan hblank_ly_scx y lcdon*, Mooneye 81 → 84. PR #5 mergeado.
- 2026-11-07 — N64 subproyecto 1 (rama `n64/base`): PeterLemon 91/94, n64-systemtest 2659/3721. Siguiente: RSP. PR #6 mergeado.
- 2026-11-07 — N64 subproyecto 2: núcleo escalar y DMA de SP. Pruebas unitarias N64 119/119,
  PeterLemon 91/94 y n64-systemtest 2824/3721. Siguiente: unidad vectorial.
- 2026-11-07 — N64 subproyecto 2: unidad vectorial integrada. Pruebas unitarias N64 121/121 y
  n64-systemtest 2977/3721. Siguiente: RDP.
- 2026-11-07 — N64 subproyecto 3: interfaz DPC, rectángulos y sincronización. Pasan los siete
  casos básicos de RDP de n64-systemtest. Siguiente: triángulos sin textura.
- 2026-11-07 — N64 subproyecto 3: triángulos planos en modo `FILL`, con recorte y guardado de
  comandos parciales. Pruebas unitarias N64 126/126. Siguiente: color sólido en modo de un ciclo.
- 2026-11-07 — N64 subproyecto 3: triángulos opacos en modo de un ciclo, cobertura y color.
  Pruebas unitarias N64 129/129. Siguiente: rectángulos texturizados en modo `COPY`.
- 2026-11-07 — N64 subproyecto 3: TMEM y rectángulos RGBA5551 en modo `COPY`. Pruebas
  unitarias N64 131/131, casos PeterLemon registrados en CTest 91/91 y n64-systemtest
  2984/3721. Siguiente: CI4/CI8 y TLUT.
- 2026-11-07 — N64 subproyecto 3: rectángulos CI4 y CI8 con paletas TLUT en modo `COPY`.
  Pruebas unitarias N64 133/133 y n64-systemtest 2984/3721. Siguiente: rectángulos
  texturizados en modo de un ciclo.
- 2026-11-07 — N64 subproyecto 3: rectángulos texturizados de un ciclo con muestreo puntual.
  Pruebas unitarias N64 135/135 y n64-systemtest 2984/3721. Siguiente: filtrado de tres muestras.
- 2026-11-07 — N64 subproyecto 3: filtrado de tres muestras en rectángulos de un ciclo.
  Pruebas unitarias N64 137/137 y n64-systemtest 2984/3721. Siguiente: triángulos opacos texturizados.
- 2026-11-07 — Triángulos texturizados opacos con interpolación afín en el RDP.
  Pruebas unitarias N64 140/140 y n64-systemtest 2984/3721.
- 2026-11-07 — Corrección de perspectiva con S, T y W en triángulos opacos del RDP.
  Pruebas unitarias N64 142/142 y n64-systemtest 2984/3721.
- 2026-11-07 — Trabajo de RSP/RDP pasado a la rama `n64/rsp-rdp` (estaba sin commit en `main`).
  Triángulos Gouraud de un ciclo. Pruebas unitarias N64 143/143. Siguiente: Z-buffer.
- 2026-11-07 — N64 subproyecto 3: Z-buffer opaco en triángulos. Pruebas unitarias N64 144/144,
  n64-systemtest 2984/3721. Siguiente: mezcla con el framebuffer o shade con texturas.
- 2026-11-07 — N64 subproyecto 3: blender de un ciclo con lectura del framebuffer. Pruebas
  unitarias N64 145/145, n64-systemtest 2984/3721. Siguiente: shade con texturas.
- 2026-11-07 — N64 subproyecto 3: triángulos con textura modulada por shade. Pruebas unitarias
  N64 146/146, n64-systemtest 2984/3721. Siguiente: combinador general.
- 2026-11-07 — N64 subproyecto 3: combinador general de un ciclo en lugar de los casos fijos.
  Pruebas unitarias N64 148/148, n64-systemtest 2984/3721. Siguiente: modo de dos ciclos.
- 2026-11-07 — N64 subproyecto 3: modo de dos ciclos en combinador y blender. Pruebas unitarias
  N64 150/150, n64-systemtest 2984/3721.
- 2026-11-08 — PR Ezy01v1/EzyNintendoEmulator#7 (n64/rsp-rdp: RSP y rasterizador RDP) mergeado a main.
- 2026-11-08 — N64 subproyecto 3: alpha compare (umbral fijo), cvg_x_alpha y alpha_cvg_sel en el blender. Pruebas unitarias
  N64 152/152, n64-systemtest 2984/3721. Pendiente: alpha compare con umbral aleatorio, modos Z, chroma key, ruido.
- 2026-11-08 — PR #8 (alpha compare) mergeado. N64 subproyecto 3: modos Z transparente, interpenetrante y decal (sin DZ);
  Z solo se escribe si el blender escribe el pixel. Pruebas unitarias en verde, n64-systemtest 2984/3721.
  Pendiente: rangos DZ, ajuste de cobertura del modo interpenetrante, chroma key, ruido.
- 2026-11-08 — N64 subproyecto 3: rangos DZ (DZ del pixel por pendientes o prim depth, código de 4 bits, ensanche por
  precisión, overflow de cobertura). Pruebas unitarias en verde, n64-systemtest 2984/3721.
  Pendiente: bits DZ ocultos (se toman como 0), ajuste de cobertura del modo interpenetrante, chroma key, ruido.
- 2026-11-08 — PR #10 (modos Z y DZ) mergeado. N64 subproyecto 3: Set Key R/GB, KEY_CENTER/KEY_SCALE y chroma key
  en el combinador (alfa = margen mínimo), ruido determinista (LCG) y alpha compare con umbral aleatorio.
  Save state v10. Pruebas unitarias en verde, n64-systemtest 2984/3721.
  Pendiente: K4/K5 (convert), fracciones de LOD, TEXEL1 del pixel siguiente, bits DZ ocultos, cobertura interpenetrante.
- 2026-11-08 — N64 subproyecto 3: Set Convert (K4/K5) y PRIM_LOD_FRAC de Set Primitive Color en el combinador.
  LOD_FRACTION sigue en 0 hasta tener mipmapping. Pruebas unitarias en verde, n64-systemtest 2984/3721.
- 2026-11-08 — N64 subproyecto 3: mipmapping en triángulos (LOD por pixel desde el paso de S/T, tile por nivel,
  LOD_FRACTION, nivel mínimo y máximo). Pruebas unitarias en verde, n64-systemtest 2984/3721.
  Pendiente: LOD en rectángulos, sharpen y detail, TEXEL1 del pixel siguiente, bits DZ ocultos, cobertura interpenetrante.
- 2026-11-08 — N64 subproyecto 3: texturas sharpen (fracción negativa al ampliar) y detail (tile de detalle + cadena
  desplazada). Pruebas unitarias en verde, n64-systemtest 2984/3721.
  Pendiente: LOD en rectángulos, TEXEL1 del pixel siguiente, bits DZ ocultos, cobertura interpenetrante.
- 2026-11-08 — N64 subproyecto 3: LOD en rectángulos texturizados (paso constante DsDx/DtDy, nivel máximo 0, sharpen
  y detail). Pruebas unitarias en verde, n64-systemtest 2984/3721.
  Pendiente: TEXEL1 del pixel siguiente, bits DZ ocultos, cobertura interpenetrante.
- 2026-11-08 — N64 subproyecto 3: en dos ciclos, el TEXEL1 del ciclo 1 es el TEXEL0 del pixel siguiente (triángulos y
  rectángulos). Pruebas unitarias en verde, n64-systemtest 2984/3721.
  Pendiente: bits DZ ocultos, cobertura interpenetrante.
- 2026-11-08 — PR #11 mergeado. N64 subproyecto 3: bits ocultos de RDRAM para los 2 bits bajos de DZ (mapa disperso,
  save state v11; los fills los borran) y ajuste de cobertura del modo Z interpenetrante. Pruebas unitarias en verde,
  n64-systemtest 2984/3721. ROM para probar: Mario Kart 64 en E:\Rom nintendo (fuera del repo).
  Pendiente RDP: shift del blender en interpenetrante, bits ocultos de color 5551 y de escrituras de CPU.
- 2026-11-08 — PR #12 mergeado. Mario Kart 64 llega a la pantalla de título (runner sin ventana, Release ~0,1 s/frame).
  Fill Rectangle en 1 y 2 ciclos ahora pasa por combinador y blender (los fundidos a negro de MK64 se descartaban).
  Las estelas del logo giratorio parecen un efecto del juego (sin confirmar contra hardware).
  Siguiente: ventana con imagen y control para N64, y velocidad.
- 2026-11-08 — Frontend: soporte de gamepad (SDL3) en la interfaz System y mapeo al mando de N64 (stick izquierdo,
  C con stick derecho, LT=Z, RB/RT=R, LB=L). La ventana y el teclado de N64 ya existían. Pendiente: probar MK64 jugando
  (va lento, ~1/6 de tiempo real) y acelerar la emulación.
- 2026-11-08 — Velocidad N64: perfil de MK64 (CPU ~40% con el bucle de pasos, RSP ~22%, RDP ~12%, planificador ~12%).
  Release con LTO y PDB, próximo evento del planificador en caché, frontend con máx. 2 frames por dibujo.
  300 frames de MK64: 29 s -> 23 s (sigue ~4x más lento que tiempo real). Probé dejar que el RSP corra por lotes
  con retraso: no aceleró y colgó una prueba; descartado. Siguiente: decodificación en caché de la CPU, SIMD en el RSP.
- 2026-11-08 — PR #14 mergeado (gamepad + velocidad). Recordatorios al día: RDP marcado como terminado y plan
  de velocidad N64 en etapas (Subproyecto 4). Próxima sesión: Etapa 1 (intérprete en caché, SIMD en RSP, RDP en hilo).
- 2026-11-09 — Velocidad N64, CPU (rama `n64/cpu-decode-cache`): salto del bucle ocioso exacto al ciclo, RDRAM directo,
  vía rápida del RSP en el planificador. MK64 300 cuadros 20,1 s → ~15,5 s con imagen idéntica. 154/154 pruebas,
  n64-systemtest 2984/3721. Siguiente: RSP en lote durante el bucle ocioso, luego SIMD en el RSP.
- 2026-11-09 — RSP/RDP en lote durante el bucle ocioso de la CPU, cortando exacto en la interrupción. MK64 300 cuadros
  ~9 s (antes 20,1 s), imagen idéntica, 154/154 pruebas, n64-systemtest 2984/3721. Ahora pesa el RSP
  (vector multiply/alu) y el RDP. Siguiente: SIMD en `RspVector`.
- 2026-11-09 — RSP vectorial por plantillas de opcode: MK64 300 cuadros ~7,9 s (≈38 cuadros/s), imagen idéntica,
  154/154 pruebas, n64-systemtest 2984/3721. Siguiente: RSP escalar con reloj local, o RDP en otro hilo.
- 2026-11-09 — RSP con reloj local: MK64 300 cuadros ~7,3 s (≈41 cuadros/s; empezó el día en 20,1 s), imagen idéntica,
  154/154 pruebas, n64-systemtest 2984/3721. Siguiente: abrir PR de `n64/cpu-decode-cache`; luego RDP en otro hilo o JIT.
- 2026-11-10 — PC local sincronizada con PR #15. ROM de MK64 extraída a `roms/` y SHA-1 verificado contra
  n64decomp/mk64: coincide con USA. Compilados frontend y runner Release. Perfil temporal en `build/`:
  RSP escalar ~13 %, ejecución local RSP ~6 %, depth_test del RDP ~7 %, N64::step ~7 % (tiempo propio).
  Ruta rápida de Z opaco/transparente: CPU media de 300 cuadros 15,656 → 15,164 s (~3 % menos),
  tiempo real 19,706 → 19,491 s (~15 cuadros/s en esta PC), comparaciones BMP exactas en todas las ejecuciones.
  Suite N64 Debug en verde con `ctest --preset debug -R '^ezy_n64_tests$'`.
  No se volvió a ejecutar n64-systemtest: su ROM no está disponible en esta PC.
  La lentitud sigue pendiente; siguiente: optimización mayor de RSP/RDP (hilo o HLE/JIT según perfil).
- 2026-11-10 — Preparado el diseño de RDP en otro hilo tras el visto bueno para continuar.
  Revisión técnica sin preguntas importantes pendientes. CPU conserva DPC, tiempo e interrupciones;
  trabajador dueño del rasterizador, con reservas por página y barreras también en la RAM directa
  del VR4300, DMA, VI y estados guardados. No se implementó todavía: falta aprobar el diseño.
  La autorización para publicar en `main` continúa pendiente; no se reintentó el push rechazado.
- 2026-11-10 — Implementado el RDP en hilo en `codex/n64-threaded-rdp`: trabajador ordenado,
  reservas por páginas y separación de DPC/rasterizador. Revisión técnica detectó un borde inclusivo
  de COPY/fill que podía dejar una página sin reservar; corregido con regresión RED→GREEN.
  176 casos y 1594 comprobaciones pasan tanto en síncrono como con hilo. MK64: BMP exactos a
  120/300/600 cuadros y estados cruzados con continuación 300+120 idénticos.
  Medición alternada (tres por modo): 11,311 s síncrono vs 12,961 s hilo; el hilo tarda 14,6 % más.
  141724 paquetes y ~62000–65000 esperas por 300 cuadros, sin saturar la cola. Se conserva síncrono
  por defecto y el hilo queda experimental. No se ejecutaron n64-systemtest (ROM ausente) ni TSan
  (sin toolchain compatible preparado). Siguiente: nuevo perfil y decisión de Etapa 2, no cambiar ROM.
  Sin merge ni push; la publicación sigue requiriendo autorización explícita.
- 2026-11-10 — Etapa 2, rama `codex/n64-rsp-speed`: perfil síncrono actualizado. `/Ob3` comparado
  sin caché incremental LTCG: mediana 12,692 → 12,673 s, sin ganancia real clara; retirado.
  Despacho directo COP2/LWC2/SWC2: 11,561 → 12,124 s, 4,9 % peor; retirado. Tres pares alternados
  por experimento, imagen exacta. No quedó ninguno de los cambios de rendimiento en producción.
  Se conserva una prueba diferencial del RSP en 41 límites de ciclo, con r0, delay slot vectorial,
  memoria, COP2, evento externo y BREAK con IRQ: 177/177 casos y 1963 comprobaciones en ambos
  modos RDP. Las marcas de hora de slots inactivos del planificador no son observables; la prueba
  compara eventos pendientes/próximo evento y todo el estado RSP/MI, no esos residuos históricos.
  Preparado y revisado diseño JIT del RSP, sin preguntas técnicas importantes pendientes; falta
  aprobación antes de instalar AsmJit o implementar. La ROM histórica de systemtest es `196f542`;
  su repo actual remite a nemu64-test, cuyos nuevos totales no deben confundirse con 3721.
- 2026-11-10 — JIT opcional del RSP implementado en `codex/n64-rsp-jit` con AsmJit
  `677a10bac2c24f7e068cf1f9e675bf51c7b534ea`, bloques de hasta 32 instrucciones,
  fallback y estados compatibles. Corregida la lectura nula de la captura: reset suave
  del allocator conservaba enlaces obsoletos; reset duro entre bloques nativos y regresión.
  Cuatro suites Debug: 187 casos / 2857 comprobaciones cada una; OFF: 179 / 1973 en
  ambos modos RDP, sin AsmJit. ON restaurado y runner/frontend Release recompilados.
  Imágenes exactas MK64 a 120/300/600 campos y estados entre backends. Tres pares fríos:
  mediana 11,139 s intérprete vs 45,708 s JIT, CPU 9,500 vs 39,391 s. JIT compila
  191691 bloques por 300 campos (33,660 s medianos), con 71,2 % de instrucciones nativas.
  Queda experimental: la lentitud sigue pendiente. Evaluar reutilizar traducciones de
  microcódigo idéntico; no repetir el JIT actual como mejora demostrada. ROM histórica
  systemtest ausente, baseline sin verificar. Revisión técnica completada, sin merge/push.
- 2026-11-11 — Continuación autorizada: caché histórica del JIT por PC y ventana exacta
  de hasta 32 instrucciones, además de la tabla rápida por generación. Invalidar IMEM
  desconecta la tabla rápida; agotar los 16 MiB de código hace reset duro y limpia
  ambas tablas. Las claves no se serializan y solo se retienen compilaciones exitosas.
  Regresión RED: A/B/A/B compilaba 4 bloques en vez de 2; múltiples generaciones,
  672 en vez de 224. GREEN tras el cambio. Cobertura de cambios internos y del último
  opcode, PC distinto con bytes iguales, final de IMEM, presupuesto y allocator.
  Revisión técnica independiente sin hallazgos. Imágenes MK64 exactas a 120/300/600
  campos y estados completos cruzados en ambas direcciones tras 300+120 campos.
  Tres procesos fríos por backend, alternados y sin compilaciones simultáneas:
  intérprete 16,678 / 11,164 / 13,716 s; JIT 30,099 / 17,029 / 12,182 s.
  Medianas de tiempo real 13,716 / 17,029 s (JIT 24,16 % más lento en este lote);
  CPU 11,531 / 11,406 s. La variación es alta: no demuestra ganancia global del 10 %.
  Por 300 campos: 1.316 compilaciones, 190.375 reutilizaciones, ningún vaciado;
  compilación mediana 0,750 s, mismas 76.828.052 instrucciones nativas / 31.073.143
  interpretadas. Datos en `build/rsp-cache-benchmark.json`; script local de medición
  `build/benchmark-rsp-cache.ps1`. Mantener intérprete y RDP síncrono por defecto.
  La ROM histórica systemtest sigue ausente. Sin merge/push ni ROMs en commits.
  Verificación final: `ctest --preset debug` 7/7 suites; N64 189 casos / 3562
  comprobaciones por combinación. OFF: 179 / 1973 en ambos modos RDP, sin AsmJit.
  ON restaurado y runner/frontend Release recompilados. La rama sigue local;
  `git pull --ff-only` no aplicó cambios porque no tiene upstream configurado.
- 2026-11-11 — Rama `codex/n64-rsp-jit` publicada hasta `e7cc68f` con autorización
  del usuario y upstream configurado; sigue sin merge a main. `git pull --ff-only`
  al retomar confirmó que estaba al día. Perfil RIP comparativo de 300 campos MK64:
  intérprete 1595 muestras / JIT 1783; sin resolver 2,0 / 2,5 %. RSP agrupado
  41,6 / 41,9 %, RDP 28,3 / 25,4 %, CPU VR4300/COP0/COP1/TLB 10,1 / 9,5 %.
  Los tiempos del muestreador no son benchmarks; porcentajes propios, no inclusivos.
  Experimento: clasificación compartida de opcodes para evitar entrar al JIT antes
  de fallback. Pasó las siete suites y revisión independiente sin hallazgos.
  Base/candidato compilados con LTCG completo, mismo preset y sin cambios de flags.
  Seis ejecuciones frías alternadas favorecieron al candidato, pero el lote de orden
  complementario invirtió el resultado real. Doce imágenes exactas, mismos contadores
  de instrucciones y compilaciones. CPU mejor solo en 3/6 parejas, mediana emparejada
  +1,42 % de CPU; tiempo real −5,28 %, con cambios de −31 % a +89 %. No hay ganancia
  consistente: cambios de producción retirados, conservada la caché de `e7cc68f`.
  Informe y método en `docs/performance/2026-11-11-rsp-execution.md`; datos y scripts
  locales en `build/rsp-execution-*.json`, `build/rsp-entry-benchmark*.json` y
  `build/rsp-entry-analysis.json`. Siguiente: trabajo vectorial del RSP; no ampliar
  CPU JIT ni repetir omisión de entradas como mejora demostrada. Intérprete y RDP
  síncrono siguen predeterminados. ROM histórica systemtest aún ausente.
  Verificación final tras retirar el experimento: `ctest --preset debug` 7/7;
  189 casos / 3562 comprobaciones por combinación N64. Runner y frontend Release
  recompilados. Revisión independiente de las conclusiones sin hallazgos. Se
  conservan informe y notas; ningún cambio nuevo de producción.
- 2026-11-11 — Perfil de frecuencia vectorial MK64 (300 campos): histogramas
  intérprete/JIT idénticos, con imágenes exactas. VMADN 6.713.927, VMADH 5.313.818,
  VMADM 3.589.466. Transferencias simples de 2/4/8 bytes: 16.066.225 en conjunto.
  Se emiten LBV/LSV/LLV/LDV y sus stores desde la vista actual de registros, con
  respaldo al helper sin vista, DMEM con máscara 4095 y semántica exacta de elementos.
  Primera prueba RED: sin helper retiraba 0 en vez de 1; GREEN tras implementación.
  4096 combinaciones, helper C++ real y cambio de puntero en caché con registro 31.
  La primera versión solo por bytes no mejoró (CPU mediana 9,688 → 9,844 s);
  se refinó con word/dword para tramos que caben, guardando los cruces por bytes.
  Las siete suites pasan: N64 192 casos / 36344 comprobaciones por combinación.
  OFF: 179 / 1973 en ambos modos RDP; ON restaurado y runner/frontend Release
  recompilados. Imágenes exactas a 120/300/600 campos y estados completos entre
  backends, en ambas direcciones tras 300+120. Revisión técnica sin hallazgos.
  Dos lotes complementarios (12 procesos fríos), base y candidato JIT con LTCG
  completo, sin contadores ni compilaciones simultáneas: CPU favorable en 5/6
  parejas, reducción mediana emparejada 8,77 %. Medianas agrupadas CPU 15,172 /
  13,891 s; reales 26,623 / 20,490 s. Tiempo real muy variable: no prometer su
  reducción emparejada del 25,37 % como aceleración general. Mismos 1316 bloques,
  190375 reutilizaciones y cero vaciados. Se conserva la variante agrupada en el
  JIT experimental; intérprete/RDP síncrono predeterminados, sin merge a main.
  Informe: `docs/performance/2026-11-11-rsp-vector-memory.md`; datos locales en
  `build/vector-frequency-*.log`, `build/vector-native-jit*.json` y
  `build/vector-native-analysis.json`. Contadores temporales retirados. Siguiente:
  medir coste del grupo VMADN/VMADH/VMADM antes de ampliar la emisión nativa.
- 2026-11-11 — Trabajo VMADN interrumpido por cierre de la PC y pausado explícitamente
  por el usuario. Se añadió una microprueba reproducible por opcode y se eligió
  VMADN por frecuencia/coste. Hay una implementación AVX2 local con comprobación
  CPU/OS, objeto separado sin LTCG, respaldo escalar y pruebas nuevas; no está
  completada su validación ni se ha publicado. Prueba aislada RED contra kernel
  vacío y GREEN con implementación: 20480 comprobaciones. El despacho público y
  sus pruebas completas son cambios posteriores, aún sin ejecución verificada.
  Se guardaron estados escalares de referencia a 120/300/600 campos antes de
  conectar el despacho acelerado y datos sintéticos en `build/vmad-before.csv`.
  Últimas compilaciones: Debug falló con Lib.exe 1102 y aviso OutOfMemory;
  Release con LNK1201 al escribir el PDB. En ese momento C: tenía menos de 10 MB
  libres; se retiraron 145,5 MiB de caches regenerables .iobj/.ipdb dentro de
  build/default. No se repitió la compilación después ni se midió el candidato.
  Comprobación ligera tras la petición de pausa: archivos locales conservados,
  último commit/remoto `f22e0a7`; LastTest.log completo es anterior al trabajo
  VMADN. No atribuirle esas siete suites previas a la implementación nueva.
  Reanudar con recursos controlados, una tarea pesada a la vez. Pendientes:
  compilar y ejecutar pruebas públicas de selectores/alias/flags/división,
  verificar respaldo escalar y AVX2 desactivado, comparar los estados completos
  contra las referencias y medir el efecto global antes de conservar/publicar.
- 2026-11-11 — El usuario pidió publicar los cambios pendientes en la rama para
  continuar desde otra PC. Checkpoint WIP explícito, sin ejecutar nuevas pruebas
  ni compilaciones. Se incluyen kernel, despacho, pruebas, microbenchmark, scripts
  portables por ruta y guía `docs/performance/2026-11-11-vmadn-handoff.md`, con los
  errores y validaciones pendientes. Las referencias binarias se regeneran en la
  otra PC con AVX2=OFF; no se publican ROMs ni estados con memoria del juego.
  La pausa de trabajo pesado continúa; publicar no implica validar ni mergear.
- 2026-11-12 — Retomada la rama `codex/n64-rsp-jit` en la otra PC. Validado el
  checkpoint VMADN: OFF pasa las cuatro suites N64 (193 casos / 48632
  comprobaciones cada una); ON pasa las siete suites, con 194 / 69112 en cada
  combinación N64. Despacho AVX2 confirmado, 30 checksums del microbenchmark
  iguales y comparación automática añadida al script (incluida prueba de rechazo
  de un checksum alterado). Estados completos de MK64 iguales a 120/300/600,
  también JIT/AVX2 frente a intérprete escalar a 600; continuidad cruzada en ambos
  sentidos a 300+120 e imágenes de doce ejecuciones alternadas exactas. ROM
  histórica systemtest encontrada aquí: termina con JIT/AVX2 y conserva 2984/3721.
  Sin ganancia de CPU: medianas +0,42 % intérprete / +1,86 % JIT. AVX2 queda como
  experimento OFF por defecto; no ampliar a VMADM/VMADH ni activar JIT por defecto
  con este resultado. Informe `docs/performance/2026-11-12-vmadn-validation.md`.
  Configuración local restaurada a AVX2=OFF con frontend habilitado; runner,
  benchmark y ezyemu Release recompilados. Prueba final: kernel escalar y captura
  de MK64 exacta a 300 campos. Los ejecutables de ambas variantes siguen en build/.
- 2026-11-12 — Medición en carrera de MK64 (1500–1900) con nueva ventana del runner,
  CPU/tiempo real y script de parejas alternadas. JIT sin ventaja consistente:
  medianas 21,84 campos/s intérprete / 21,13 JIT en el primer lote. Perfilador
  opcional por muestreo Windows x64, ejecutado aparte del benchmark: RDP ~32 %,
  mapa DZ/árbol ~6,7 % y `RtlAllocateHeap` ~2,1 %. Bits DZ ahora en arreglo directo
  de 4 MiB, con contador y formato sparse v11 idéntico. Las tres parejas de
  comparación mejoran CPU en 15,25 / 13,61 / 13,06 %; medianas 22,91 → 26,53
  campos/s (+15,77 % de velocidad en esa escena). Imágenes y estados completos
  exactos a 1900 en todos los procesos y perfiles. Suite completa 7/7, N64
  197 casos / 62488 comprobaciones por combinación; referencias sparse antiguas,
  rangos, límites y estados malformados cubiertos. Continuidad cruzada a
  1900+120 pasa. Systemtest con JIT y AVX2=OFF termina y conserva 2984/3721.
  Perfil posterior sin muestras de mapa/árbol ni `RtlAllocateHeap`; siguiente
  foco medible: combinador, escritura de píxeles y texturas del RDP. Runner y
  frontend Release recompilados. Informe `docs/performance/2026-11-12-n64-race.md`;
  herramientas en `tools/n64_runner/README.md`. Valores predeterminados sin cambios.
- 2026-11-12 — Continuación del combinador: probadas tabla de referencias y
  simplificación de productos nulos. Dos lotes complementarios por candidato,
  seis parejas cada uno (24 procesos fríos, tramo 1500–1900). Ambos conservan
  imagen/estado, pero solo 4/6 parejas favorables: medianas CPU 0,94 % y 0,86 %,
  menores que la variación observada. Se retiran ambos cambios de producción;
  el código del renderer queda en `70e5e64`, con su mejora DZ previa intacta.
  Quedan tres pruebas de conformidad (274 comprobaciones): RGB/alfa, selectores
  especiales, dos ciclos, productos nulos y avance incondicional de ruido.
  `benchmark-race.ps1` añade `-Reverse` para el lote complementario. Restaurado
  el motor y recompilado: siete suites pasan, N64 200 / 62762 por combinación;
  runner/frontend Release reconstruidos y estado a 120 idéntico a la referencia.
  No se repitió systemtest porque el core final no cambia; su baseline verificado
  sigue siendo el de `70e5e64` (2984/3721). Informe y datos locales documentados
  en `docs/performance/2026-11-12-n64-combiner.md`. Siguiente hipótesis: decodificar
  parámetros uniformes por cambio de estado, con pruebas de invalidación/restore.
- 2026-11-12 — Continuación: precodificación de selectores y uniformes del
  combinador implementada experimentalmente, con reconstrucción al recibir
  órdenes y al cargar estado. Seis procesos fríos de MK64 (1500–1900) conservaron
  exactamente imágenes y estados completos; CPU por pareja -4,50 %, +0,27 % y
  -2,15 % de reducción, mediana -2,15 %. Se retiró la caché de producción; el
  renderizador vuelve al de `70e5e64`. Quedan dos pruebas nuevas de cambios
  sucesivos de selectores, colores, clave, conversión y LOD. Las siete suites
  pasan con el core restaurado: N64 202 / 62774 por modo. Runner y frontend
  Release reconstruidos; estado a 120 idéntico a la referencia. No se repitió systemtest porque el core final
  coincide con el baseline que obtuvo 2984/3721. Informe
  `docs/performance/2026-11-12-n64-combiner-predecode.md`; siguiente foco:
  escritura de píxeles opacos, luego muestreo de textura.
- 2026-11-13 — Cerrada la continuación iniciada el 12: probado recíproco exacto en la división final del
  mezclador (denominadores 1..62; numeradores posibles comprobados exhaustivamente).
  CPU por pareja -3,86 / -3,58 / +0,96 % de reducción: retirado. Probado compartir
  parámetros de lectura entre taps de una textura filtrada; CPU +11,20 / -1,08 /
  -1,29 %, con una primera referencia atípicamente lenta: retirado. Ambos
  candidatos pasaron las siete suites Debug y las doce imágenes y estados
  completos de MK64 coincidieron. Core de producción restaurado al de `70e5e64`.
  Verificación final con core restaurado: siete suites, N64 202 / 62774 por modo;
  runner/frontend Release reconstruidos y estado a 120 idéntico a la referencia.
  Systemtest no repetido: core de producción sin cambios desde el baseline
  verificado (2984/3721).
  Informe `docs/performance/2026-11-12-n64-pixel-texture.md`. Próximo paso:
  instrumentar distribución de modos/ramas del RDP antes de otra optimización.
- 2026-11-14 — Añadidos contadores RDP opcionales, OFF por defecto; medidos modos,
  textura y blender en la carrera MK64 1500–1900 con imagen/estado completos
  idénticos. Informe `docs/performance/2026-11-14-n64-rdp-frequency.md`.
- 2026-11-15 — Descartadas dos variantes de despacho del blender por primitiva:
  indirecta -2,49 % de reducción CPU; directa +0,45 %, solo 3/6 parejas favorables.
  Dieciocho imágenes y estados idénticos. Informe
  `docs/performance/2026-11-15-n64-blender-dispatch.md`.
- 2026-11-15 — Medición conjunta: 200 rectángulos planos generan 15.248.200
  píxeles de resultado constante. Conservada ruta que evalúa un píxel y replica
  sus bytes con guardas de modos, bordes, campos y memoria. Seis parejas: 5/6
  favorables, reducción CPU mediana 5,28 % (complementario 3/3, mediana 6,15 %).
  Doce imágenes y estados completos idénticos. Nuevas pruebas de equivalencia
  y fallback: siete suites, N64 204 / 64330 por modo. Informe
  `docs/performance/2026-11-15-n64-constant-rectangle.md`.
  Cierre validado: contadores OFF, ejecutables Release reconstruidos; systemtest
  2984/3721 sin regresiones y continuación cruzada de estado a 1900+120 aprobada.
- 2026-11-15 — Actualizado perfil tras rectángulos constantes: 8258 muestras y
  0 errores; combinador/ecuación ~11,02 %. Medida atribución por opcode, texels y
  gradientes. Descartado atajo de fórmula SHADE: 3/6 parejas favorables, mediana
  CPU +0,86 %, regresiones hasta 13,33 %. Doce imágenes/estados iguales. Se conserva
  la mejora de rectángulos y se amplían pruebas de saturación, ruido y key:
  N64 206/65381 por modo. Informe `docs/performance/2026-11-15-n64-shade-only.md`.
  Cierre: contadores OFF, siete suites aprobadas con el combinador restaurado,
  runner/frontend Release reconstruidos y comparación a 120 idéntica.
- 2026-11-17 — MK64 probado en `ezyemu`: las capturas del juego (101 de la demo, 48 campos seguidos
  y 40 de la ventana) se ven coherentes; lo que falla es la ventana, que abre con la imagen recortada
  por un `imgui.ini` guardado maximizado (pendiente). Runner: modo `--series <prefijo> <primero>
  <último> <paso>`. RDP en hilo rehecho: la fila de DMA del SP espera solo su rango de RDRAM en vez
  de drenar todo; las cargas de textura reservan su rango real y no toda la RAM; cola SPSC sin
  candado por paquete (16384 paquetes, el hueco se libera al copiar el paquete) y reservas por
  ranura. `Sync Full` sigue drenando (la prueba lo exige y no costaba casi nada). Carrera
  1500–1900 en esta PC (i7-4790), dos pares: síncrono 15,5/16,6 s, hilo **14,2/13,3 s**; imagen
  y estado final idénticos, continuación cruzada 300+120 aprobada, siete suites aprobadas.
  **`ezyemu` usa ahora el RDP en hilo por defecto** (runner y pruebas siguen síncronos salvo
  `--rdp-threaded`). El hilo principal (CPU + RSP) es ahora el límite (~30 campos/s de 60).
- 2026-11-17 (2) — Perfil del hilo principal en la carrera (`--profile`): RSP 35 %, CPU ~34 %,
  esperando al RDP 20 %. La espera venía casi toda de escribir `AI_LEN` (drenaba el RDP en cada
  búfer de audio, ~3 s de 14,5) y, quitada esa, de `Sync Full`; hay que quitar las dos juntas o
  la espera solo se muda. Ahora el AI espera solo el rango de su búfer y `Sync Full` no drena
  (todos los observadores de RDRAM ya esperan su rango). Carrera 1500–1900: hilo **12,9–13,3 s
  (~31 campos/s)**, síncrono 17,1 s; imagen y estado idénticos en ambos modos, continuación
  cruzada 300+120 y siete suites aprobadas. El JIT del RSP es más lento que el intérprete en MK64
  (25,9 frente a 28,7 campos/s). Siguiente: HLE del audio del RSP, luego la CPU.
- 2026-11-17 (3) — HLE de audio (`rsp_audio_hle.cpp`): el microcódigo de audio de MK64 es el
  conjunto "NEAD" (opcodes hasta 0x16, no ABI1); se reconoce por el hash de sus datos (el "texto"
  de 4 KiB no es estable) y la tabla del resampler se lee de esos datos (+0x100). Tres fórmulas
  medidas contra el RSP con un oráculo (lista sintética en la primera tarea real): RESAMPLE
  redondea cada tap, MIXER es `(d·0x7FFF + s·g + 0x4000) >> 15` (no `d + round(s·g)`), ENVMIXER
  trunca. `--audio-hle-check` corre el RSP y compara byte a byte lo que escribiría el HLE:
  **1858 tareas, 9,7 MB, 0 diferencias**. Comandos no verificados (POLEF, 0x10, ADPCM de 2 bits,
  flag 2 del resampler) dejan la tarea al RSP. RSP en la carrera: gráficos ~63 % de
  instrucciones, audio ~37 %; ~10 % del RSP es un bucle esperando su propio DMA (salto exacto
  posible, pendiente). Carrera 1500–1900 con hilo: **39,4 campos/s con HLE** frente a 33,4 sin;
  `ezyemu` lo activa por defecto (runner y pruebas no, salvo `--audio-hle`). Spider-Man (USA)
  en `E:\Rom nintendo\Spider-Man\`: pantalla negra, la CPU queda en 0x80000054–0xCC desde el
  primer campo (arranque; pendiente, no es regresión de esto).
- 2026-11-17 (4) — Spider-Man no estaba colgado: el bucle de 0x80000054–0xCC era el checksum del
  IPL3 (dura ~45 campos) y luego el juego corre y espera A en "EXPANSION PAK FOUND" / "NO
  CONTROLLER PAK". La pantalla negra era el RDP: `supported_texture` solo aceptaba RGBA16 y
  CI4/CI8, así que todo texto/logo en I4 se descartaba. Ahora muestrea I4, I8, IA4, IA8 e IA16
  (prueba nueva en `test_state.cpp`). MK64 también ganó: aparecen las nubes (imagen de la carrera
  cambió, md5 `4B16…`). Precio: el hilo del RDP dibuja más y el principal espera ~22 % por él;
  carrera con HLE ~33–35 campos/s (antes 39 sin nubes). Pendiente: RGBA32 y YUV en texturas,
  acelerar el rasterizador (triángulos con textura y mezcla), y el bucle de DMA del RSP.
- 2026-11-17 (5) — Controles: el PIF solo ejecutaba los comandos joybus al escribir PIF RAM, y
  libultra (`osContStartReadData`) solo escribe cuando cambia el comando; después solo lee y
  espera botones frescos. Ahora un bloque armado (bit 0 del byte de control) se vuelve a
  ejecutar en cada lectura SI (`Pif::before_read`); el flag va en el estado (versión 12). Con
  pulsaciones simuladas Spider-Man pasa los avisos, logos, "PRESS START" y llega al menú de
  dificultad. Prueba nueva en `test_pif.cpp`; continuación cruzada aprobada en MK64 y Spider-Man.
- 2026-11-17 (6) — Velocidad real en `ezyemu` (no el runner): menús de MK64 y Spider-Man a 60;
  carrera de MK64 ~33 con vsync porque un campo de 21 ms se redondeaba a dos refrescos. Sin vsync
  y con espera precisa: ~37. El título de la ventana muestra ahora los fps emulados. Combinador
  del RDP con tabla de fuentes en vez de switch: +4,6 % en síncrono, imagen idéntica. Cuello de
  botella actual en la carrera: el hilo del RDP (dibuja más desde las texturas I/IA) y el hilo
  principal (CPU+RSP). Audio: `AudioOut` mete silencio cuando la cola se vacía (cortes cuando
  la emulación va por debajo de 60). Opciones siguientes: RDP en varios hilos por franjas,
  estirar el audio cuando va lento, salto exacto del bucle de DMA del RSP, recompilador de CPU.
- 2026-11-17 (7) — RDP en varios hilos por franjas: cada hilo ejecuta todos los comandos (su
  propia TMEM y estado) pero solo dibuja sus filas, en grupos de 4 intercalados; el filtro va en
  `field_matches`, que ya preguntan todos los bucles de dibujo. Barreras (todos los hilos
  terminan lo anterior) al cambiar imagen de color o de profundidad y al cargar una textura de
  RDRAM que se dibujó desde la última barrera (render a textura). Bits ocultos: una tabla
  compartida sin contador exacto (bandera `used_`). Ruido: se resiembra por (primitiva, fila),
  así da igual qué hilo dibuja cada fila; el estado guarda la serie de primitivas en el hueco
  del ruido. Imagen y estado idénticos entre síncrono y por franjas en MK64 y Spider-Man;
  continuación cruzada aprobada; prueba nueva con 3 franjas y render a textura. Carrera
  1500–1900 en esta PC: 1 franja 34,6, **2 franjas 41,1**, 3 39,0, 4 35,8 (más hilos frenan al
  principal): por defecto una franja por cada 4 hilos de hardware. El usuario juega con un mando
  de Xbox One (funciona). Límite actual: el hilo principal (CPU + RSP).
- 2026-11-17 (8) — Salto exacto del bucle de espera de DMA del RSP (`RspRegs::skip_dma_wait`):
  `mfc0 rt, SP_DMA_BUSY|FULL` / `bne rt, $zero, -2` / `nop` es el 13,7 % (+1,2 % en FULL) de las
  instrucciones del RSP en MK64 (histograma temporal, ya quitado). `run()` salta las iteraciones
  enteras antes de `min(now+1, others_bound())` con registros, PC, paridad y tiempo exactos;
  20,8 M iteraciones saltadas en 1900 campos. Prueba nueva (`test_rsp_dma_wait.cpp`) contra
  `step()`, detecta dos mutaciones; siete suites aprobadas, systemtest 2984/3721, imagen y estado
  de carrera idénticos. **Ganancia ~1 % de CPU en síncrono y nula visible con RDP en hilo**: eran
  las instrucciones más baratas. Conservado por exacto; no repetirlo como pendiente. Informe:
  `docs/performance/2026-11-17-n64-rsp-dma-wait.md`. Siguiente palanca real del hilo principal:
  la ejecución de la CPU y del RSP gráfico (recompilador de CPU o HLE de F3DEX), no bucles ociosos.
- 2026-11-18 — Rama `n64/gfx-hle-port` (desde `codex/n64-rsp-jit`): se rescató lo útil de la rama
  vieja `n64/gfx-hle` (9-nov). Sus tres primeros commits (RDP en hilo viejo, bits ocultos, benchmark)
  ya estaban rehechos y se descartaron. Traído: **EEPROM de 4 Kbit** (estado v13; aún sin `.eep` en
  disco), entrada directa al RDP + traza (`--rdp-trace/--trace-from`, `tools/rdp_trace_diff`) y el
  **HLE gráfico F3DEX/F3DLX 0.95**, enganchado igual que el HLE de audio (`Bus::on_rsp_start`), con
  esperas por rango del RDP por franjas en cada lectura de RDRAM. **Apagado por defecto**
  (`--gfx-hle` en el runner; en `ezyemu` no se activa todavía). Corregido al validar: la generación de
  texturas (`G_TEXTURE_GEN`) daba valores 32 veces menores y el logo de Nintendo de la intro salía
  oscuro; ahora sale dorado y reflejante. Ojo: **el EEPROM cambia el curso de MK64**, así que la
  imagen de referencia de la carrera pasa de `4B16…` a `5ACA…` (estado `15D9…`); con el EEPROM
  desactivado la imagen vuelve a ser `4B16…`, o sea que lo demás es exacto. 248 pruebas N64, siete
  suites, systemtest 2984/3721, continuación cruzada 1700+120 con y sin HLE, Spider-Man idéntico con
  y sin HLE (su microcódigo no es F3DEX 0.95). Velocidad carrera 1500–1900 (audio HLE, RDP en hilo):
  **~39,9 → ~42,3 campos/s (+6 %)**, no el +55–70 % de la rama vieja: el HLE de audio y el RDP por
  franjas ya habían quitado ese cuello; ahora limita el dibujo. Pendientes del HLE: líneas
  horizontales sueltas mientras gira el logo (triángulos casi degenerados, quizá el recorte), no es
  bit a bit (decisión del 9-nov), `G_LOAD_UCODE` no traduce el segmento, y que el usuario lo pruebe
  jugando antes de activarlo en `ezyemu`. También en esta rama: el salto del bucle de DMA de arriba.
- 2026-11-18 (2) — EEPROM del N64 en disco: `ezyemu` carga `<rom>.eep` (512 bytes, mismo formato
  crudo que otros emuladores) al abrir y al reiniciar, y lo escribe de forma atómica cada ~60 cuadros
  si el juego escribió algún bloque, y al cerrar (`Pif::eeprom_dirty`, como los `.sav` del GBA).
  Probado en `ezyemu` con una copia de MK64: la primera vez el juego inicializa su EEPROM y se crea el
  `.eep`; la segunda lo encuentra válido y no lo reescribe. Los récords ya no se pierden al cerrar.
  Prueba nueva en `test_pif.cpp`; siete suites aprobadas.
- 2026-11-18 (3) — Audio sin cortes cuando la emulación va lenta: `AudioOut` ya no rellena con
  silencio, estira el sonido sin cambiar el tono (WSOLA, `src/frontend/time_stretch.hpp`: segmentos
  Hann de 1024, salto 512, búsqueda ±256 por correlación). El factor es 1/velocidad medida (ventanas
  de 0,25 s) por una corrección proporcional hacia 60 ms en cola (×0,5–×1,5); por encima de 250 ms
  se descarta. Con factor 1 devuelve la entrada exacta (GB/GBA a velocidad normal no cambian).
  Suite nueva `ezy_frontend_tests` (ocho en total): exactitud con factor 1, duración ×1,25/1,5/2 y
  tono a 440 Hz ±1 %, cambio de factor y silencio. En `ezyemu` con MK64 (75 s, medición temporal ya
  quitada): cola estable en ~60 ms, 0 vaciados, factor 1,4–2,6 a 40–70 % de velocidad y ~1,0 a
  velocidad completa. Falta que el usuario lo escuche. Una primera corrida de `ezyemu` se cerró sola
  a los ~56 s sin error en el registro de Windows (no se repitió; vigilar).
- 2026-11-18 (3) — HLE gráfico: tres fallos corregidos para poder activarlo. (1) **Líneas horizontales
  sueltas** en el logo que gira: las pendientes de los bordes salían de las Y exactas, pero el RDP
  empieza en la Y del encabezado cuantizada a cuartos; en un triángulo casi plano el borde menor,
  extrapolado hasta YH, caía hasta 140 px lejos del vértice. Ahora los bordes pasan por las Y del
  encabezado (como el microcódigo) y los atributos se evalúan sobre el plano exacto. (2) **Texgen**
  y (3) **iluminación**, medidos con la herramienta nueva `tools/gfx_oracle` (`gfx_oracle <rom>`):
  saca el F3DEX 0.95 real de la ROM, lo ejecuta en el RSP con listas hechas a mano y compara el búfer
  de vértices de DMEM (0x4B4, 40 bytes por vértice) con el HLE. Hallazgos: `s` sale de LookAt X
  (0x84) y `t` de Y (0x82); los valores por defecto del microcódigo son X=(0,127,0) e Y=(127,0,0)
  (el HLE los tenía al revés, y el logo de MK64 usa esos valores: no carga LookAt ni luces); la
  normal **no** se normaliza; luces y LookAt se llevan al espacio del modelo y se guardan como bytes
  `floor(unidad*127,8)`; texgen = `0x4000 + n·L` (t escalada por el verde de la luz Y / 0x80, el
  0x80 de `gdSPDefLookAt`); el modo lineal es la cúbica `u(0,6806+0,3634u²)` saturada a 0x7FFF;
  iluminación = ambiente + color·max(0, n·L)/16384. El oráculo coincide en s, t y color en 23
  experimentos (diferencia máxima 1, solo en el lineal). `G_LOAD_UCODE` sin traducir segmento es
  correcto (el DMA del SP solo usa 24 bits; GLideN64 igual). Logo con HLE ≈ LLE (de ~13.500 a ~2.300
  píxeles distintos por cuadro, buena parte la fila 239 que solo pinta LLE). Una carrera no se puede
  comparar píxel a píxel: con HLE la duración de las tareas cambia el curso del juego. `ezyemu` acepta
  `--gfx-hle` (se conserva al reiniciar con F5); sigue apagado por defecto. 254 pruebas N64, ocho
  suites aprobadas.
- 2026-11-18 (4) — Velocidad con HLE gráfico: el HLE solo daba +2,5 % (44,2 → 45,2 campos/s)
  porque el hilo principal esperaba ~29 % del tiempo al RDP, que solo estaba ocupado ~60 %. Un
  registro temporal de esperas (ya quitado) mostró que escribir `PI_RD_LEN/PI_WR_LEN` o iniciar un
  DMA del SI **drenaba todo el RDP**: con HLE, 458 + 182 drenados y ~5 s esperando en 400 campos
  (sin HLE solo 0,08 s, porque los comandos llegan de a poco). Ahora esperan solo por su rango de
  RDRAM (`Bus::prepare_pi_dma`, `Bus::prepare_range`), como la CPU, el VI y el audio. Parejas
  intercaladas en la carrera 1500–1900: con HLE **44,5 → 51,6 campos/s (+16 %)**, 5/5 a favor; sin
  HLE sin cambio (43,9 → 43,8). Estados completos a 1900 idénticos síncrono/hilo con y sin HLE,
  continuación cruzada 1700+120 con y sin HLE, systemtest en hilo 2984/3721, ocho suites. Sin
  emparejar, la misma sesión dio de 38 a 52 campos/s: comparar solo parejas. Informe:
  `docs/performance/2026-11-18-n64-dma-barriers.md`.
- 2026-11-18 (5) — Tras quitar los drenados, el hilo principal manda y `Rdp::prepare_memory` seguía
  en 13,4 % de sus muestras con una sola espera real: era el costo de *comprobar*. Cada acceso de
  la CPU a RDRAM leía con `acquire` los contadores `completed` de las franjas del RDP, que esos
  hilos escriben tras cada paquete (líneas de caché rebotando entre núcleos). Ahora
  `RdpWorker::wait_memory` mira primero sus tablas de páginas y una copia local (`completed_seen_`);
  solo relee los contadores si la página tiene un paquete más nuevo. `failed_` se sigue leyendo en
  cada llamada (la prueba de propagación de fallos lo exige). Parejas: con HLE 51,9 → **53,8
  campos/s (+3,7 %)**, 4/5; sin HLE 43,4 → 44,5 (+2,5 %), 2/3. Estados a 1900 idénticos a los del RDP
  síncrono con y sin HLE, continuación cruzada 1700+120, ocho suites. Perfil: el hilo principal es
  ~65 % CPU emulada; el siguiente salto grande es el recompilador de CPU.
- 2026-11-18 (6) — Diseño del recompilador de CPU: núcleo general (IR pequeño + backend x86-64 con
  AsmJit) con entrada MIPS para el VR4300, resultado exacto al intérprete por presupuesto de ciclos
  (un bloque corre entero solo si cabe antes del próximo evento y de Compare), meta MK64 ≥ 60 campos/s.
  Revisión independiente: corregidos los escritores del RDP/HLE para invalidar, la clave por PC virtual
  (solo kseg0 en este proyecto), la descarga de AsmJit y `idle_candidate_`. Pendiente de aprobación.
- 2026-11-18 (7) — El usuario aprobó el diseño del JIT de CPU y el criterio de la Fase 4. Escrito el plan
  de las Fases 1–3 (perfil, AsmJit compartido, IR + backend, caché, despachador "en el sitio",
  invalidación, integración, ALU/saltos/memoria nativos, medición).
- 2026-11-19 — JIT de CPU Fases 1–3 ejecutadas con subagentes (rama `n64/cpu-jit`, 24 commits): perfil
  (intérprete ~86 % del hilo principal, TLB 0 %), AsmJit compartido, IR + backend x86-64, caché de bloques,
  despachador exacto por presupuesto, invalidación en todos los escritores de RDRAM, `--cpu-jit`/
  `--cpu-jit-check`, ALU/saltos/memoria kseg0 nativos con barrera RDP en línea. Todo idéntico al
  intérprete (estados MK64 1900 en 4 combinaciones, continuación cruzada, imágenes, Spider-Man,
  systemtest 2984/3721, PeterLemon 91/91 con `--cpu-jit-check` en CTest Release). Medición: HLE
  55,74 → 62,85 (+12,8 %, 5/5), LLE 43,64 → 62,77 (+43,8 %, 3/3). Criterio de la Fase 4 cumplido.
- 2026-11-19 (2) — El usuario jugó MK64 con `--gfx-hle --cpu-jit`: fluido, un tirón. Defectos visuales: no eran
  del HLE ni del JIT (mismo cuadro idéntico con LLE). Con ares v148 como referencia y una sonda de un píxel:
  todo lo lejano llegaba con Z = 0x3FFFF. Causa: escala del Z por píxel (faltaba >> 3 de `z_correct` de
  angrylion, más el ajuste por la primera submuestra cubierta y el recorte de bits 17/18). También DZ de
  triángulos como `normalize_dzpix` (parte entera, redondeo hacia arriba). Tests de Z pasados a z << 13.
  11/11 suites, 183 pruebas Release (PeterLemon + systemtest, con y sin JIT). Runner: `--load-state`.
- 2026-11-20 — PAUSA por límite de uso, a mitad del plan del filtro VI. Para retomar en otra sesión:
  - Rama `n64/vi-output` (subida). Plan `docs/superpowers/plans/2026-11-19-n64-vi-filters.md`, diseño
    `docs/superpowers/specs/2026-11-19-n64-vi-filters-design.md`. Registro de la ejecución con subagentes
    (fuera de git): `.superpowers/sdd/2026-11-19-n64-vi-filters/progress.md` y `task-4-report.md`.
  - Hecho y revisado: Tarea 1 (cobertura de 16 bits en el RDP, bb2f1a2), Tarea 2 (etapas del filtro,
    12789dd..5341255), Tarea 3 (`Vi::output()`, 15f9d44) y los menores de la Tarea 3 (a2b3723).
  - Tarea 4 a medias, en el commit "WIP N64 VI": `--vi-raw` en ezyemu, `--vi-output` en el runner y una
    optimización de `Vi::output()` en un solo hilo SIN validar. Antes costaba 11 ms por cuadro (la
    carrera de MK64 bajaba de ~50 a ~26 campos/s); meta < 2 ms. Contra ares la salida filtrada ya se
    parece más en los 6 pares (p. ej. 13,64 → 10,37).
  - Falta: compilar y pasar las pruebas del WIP, medir `output()` en Release (media/máx) y el par de
    campos/s, repetir la comparación con ares, 183 pruebas Release, estado de MK64 idéntico, doc
    `docs/performance/2026-11-19-n64-vi-output.md`, revisión de la Tarea 4 y revisión final del branch.
    Si no baja de 2 ms en un hilo, decidir con el usuario (hilo aparte = diseño nuevo).
  - Pendientes anteriores siguen: probar `ezyemu --gfx-hle --cpu-jit` y PRs de `n64/gfx-hle-port`,
    `n64/cpu-jit` (incluye la corrección del Z, 73bc414) y `n64/vi-output`; Fase 4 del JIT.
- 2026-11-21 — Tarea 4 del filtro VI terminada en `n64/vi-output`: quitada la instrumentación que rompía la
  compilación del WIP; dither filter con SSE2, divot solo con cobertura parcial, lerp vertical una vez por
  columna y gamma por plantilla: `output()` 4,96 → 3,0 ms (de 11,3 al inicio), imágenes idénticas byte a byte
  (24 MK64 + 13 Spider-Man), estado de MK64 en 1900 idéntico, Debug 11/11, Release 183/183, contra ares
  6/6 pares mejor que el crudo. Meta de 2 ms no alcanzada: decisión pendiente con el usuario.
- 2026-11-21 (2) — Filtro VI por debajo de 2 ms: píxeles de pantalla de 4 en 4 con SSE2 (gamma con sqrtps,
  exacto), `output(..., Image&)` que reutiliza el buffer en ezyemu y runner, decodificación de 16 bits de 8 en 8.
  `output()` 3,0 → 1,7 ms. Imágenes idénticas, prueba de hashes intacta (ahora reutiliza la imagen),
  Debug 11/11, Release 183/183, estado de MK64 en 1900 idéntico (4a4c07...). Fila de basura: solo en `--vi-raw`.
- 2026-11-21 (3) — PRs #16, #17 y #18 abiertos (apilados, sin CI en el repo). Siguiente: detalles gráficos de MK64.
- 2026-11-21 (4) — Fase 4 del JIT de CPU (rama `n64/jit-smooth`, sin push): medido y cerrado. Regla de entrada +
  Assembler con asignador lineal; Compiler y `Backend` borrados; prueba aleatoria ahora contra un intérprete de IR.
  MK64 1500-1900: 63,9 → 117,9 campos/s (5/5 pares), compilación de la carrera 3495 → 303 ms; quedan campos
  lentos de compilación en 1510-1512 (objetivo 1 no cumplido). Debug 11/11, Release 183/183, SHA-1 de MK64 igual.
  Pendiente del usuario: probar el puente de DK's Jungle Parkway; luego el PR.
- 2026-11-21 (4) — PR #19 abierto: `n64/jit-smooth` → `n64/vi-output` (apilado sobre #16-#18). Fusionar en orden #16, #17, #18, #19.
- 2026-11-21 (5) — PRs #16-#19 fusionados en `main` (de arriba abajo: #19, #18, #17, #16). `main` = `n64/jit-smooth`. Desde ahora trabajar en ramas nuevas desde `main`.
- 2026-11-22 — PAUSA en GameCube, subproyecto 1 (rama `gc/base`, subida). Diseño
  `docs/superpowers/specs/2026-11-21-gamecube-base-design.md`, plan `docs/superpowers/plans/2026-11-21-gamecube-base.md`.
  Hechas y revisadas: Tareas 1–4 (CPU Gekko entera + FPU + paired singles; disco NKit/DOL/arranque HLE/mapa de
  memoria; máquina, PI, MI, VI y XFB). Suite Debug 12/12. MKDD (volcado en `E:\Rom nintendo\Mario Kart Double Dash\`,
  NKit ISO; el .zip era un 7z, extraído con un script de Python) arranca y ejecuta 132 511 instrucciones hasta
  `mtspr` MMCR0 (SPR 952) en 0x800A9654 (para la Tarea 7).
  Falta: Tarea 5 (DI, SI, EXI, AI, interfaz DSP; detenida antes de escribir nada), 6 (FIFO gráfico), 7 (runner,
  ezyemu, arrancar MKDD) y la revisión final. Registro de la ejecución (fuera de git):
  `.superpowers/sdd/2026-11-21-gamecube-base/progress.md`.
- 2026-11-23 — PAUSA (límite de uso) en GameCube, subproyecto 1 (rama `gc/base`, sin subir desde 53e42cb).
  Tarea 5 (DI, SI, EXI, AI, DSP) hecha y revisada: 8635847 + 54e3c03. ARAM ≥ 16 MiB = puerto de expansión
  vacío (como el hardware y Dolphin). Tarea 6 (FIFO gráfico) hecha: ce75746 + correcciones 2c0f3fc; falta
  confirmar la re-revisión de esas correcciones. Falta: Tarea 7 (runner, ezyemu, MKDD) y la revisión final.
  Ojo: el Release incremental (LTCG) de ezy_gc_tests compiló mal dos veces; borrar los objetos Release de GC
  antes de fiarse de un resultado Release. Registro: `.superpowers/sdd/2026-11-21-gamecube-base/progress.md`.
- 2026-11-23 (2) — GameCube, subproyecto 1, Tarea 7 hecha (rama `gc/base`): `ezy_gc_runner` (estadísticas cada
  60 campos, `--trace N`, `--screenshot`, `--dump-end`), `GameCubeSystem` en ezyemu, y MKDD hasta su bucle
  principal. Paradas resueltas: SPR del monitor de rendimiento (MMCR0…PMC4), puerto serie 1 vacío (EXI 0:2),
  saludo `DSP_INIT` y protocolo de correos del microcódigo Zelda (CRC 0x2FCDF1EC), PIINT; además el ancho
  del XFB sale de WPL (MKDD usa 608). Criterio: 618 campos seguidos con FIFO y VI (3-620), sin paradas.
  Registro: `docs/progress/2026-11-21-gamecube-mkdd-boot.md`. Falta la revisión final y el PR.
- 2026-11-24 — GameCube, subproyecto 1: Tareas 1–7 hechas y revisadas (rama `gc/base`, sin subir; último 2e9d615).
  La revisión de la Tarea 7 pidió que MMCR0/MMCR1 detengan la emulación si piden contar (no se modela el conteo;
  MKDD no lo pide). MKDD repetido: 618 campos seguidos con FIFO y VI, sin paradas. Siguiente paso: la revisión
  final de toda la rama (con la lista de detalles menores diferidos del registro
  `.superpowers/sdd/2026-11-21-gamecube-base/progress.md`), luego subir `gc/base` y abrir el PR.
  Pendiente del usuario: probar `GameCubeSystem` en ezyemu con ventana y el mando de Xbox (aún no se ha abierto).
- 2026-11-24 (2) — GameCube, subproyecto 1: revisión final de toda la rama hecha ("lista con correcciones", sin
  críticos) y sus correcciones (430c760): prueba de tiempos del VI de 60 a 3 campos (suite gc en Debug 73 → 28 s);
  el VI se detiene con error ante PAL/no entrelazado/VICLK (solo se modela NTSC 480i) y el arranque HLE rechaza
  discos PAL; errores de eventos con PC; MI por nivel; escrituras de 32 bits validadas antes de aplicar; ezyemu
  muestra "STOPPED: <motivo>" en el título. Suite Debug 12/12 (174 s); MKDD 620 campos limpios (Release).
  Rama `gc/base` subida. Pendiente: (1) el usuario abre MKDD en ezyemu con el mando (pantalla negra esperada:
  comprobar que abre, no se cierra y el mando no la tumba); (2) PR de `gc/base` a `main`; (3) subproyecto 2 (GX en
  la GPU → pantalla de título). Para el plan del subproyecto 2: el BS2 de Dolphin pone las matrices de
  post-transformación de XF en identidad; el modo 480p de MKDD hoy se detiene a propósito.
- 2026-11-24 (3) — El usuario abrió MKDD en ezyemu: la ventana corre (~4 fps, pantalla negra, esperado) y no se cae. PR #20 abierto: `gc/base` → `main`. Siguiente: fusionar #20 y empezar el subproyecto 2 (GX en la GPU).
- 2026-11-24 (4) — PR #20 fusionado en `main` (GameCube subproyecto 1). Rama `gc/base` borrada. Siguiente: subproyecto 2 (GX en la GPU → pantalla de título de MKDD), con diseño nuevo.
- 2026-12-02 — En la tarea 3 de GameCube GX (`gc/gx`), el reemplazo Z-texture U24 con RGB uniforme permite que
  el cuadrilátero inicial escriba la profundidad correcta. MKDD completó 400 campos en WARP y mostró
  a Lakitu y el semáforo sin texturas. Sigue la decodificación, la caché y el muestreo de texturas (tarea 4).
- 2026-12-02 — La tarea 4 de GameCube GX añade formatos de textura, TLUT, caché por contenido y muestreo
  con mipmaps. MKDD completó 400 campos en WARP y ya muestra detalles de textura en Lakitu y el semáforo.
  Sigue el combinador TEV de la tarea 5 para el color final.
- 2026-12-02 — La tarea 5 de GameCube GX genera el pixel shader HLSL desde el TEV (aritmética entera
  de Dolphin), con prueba alfa, mezcla de doble fuente, operaciones lógicas D3D11.1, RGBA6 con dither
  y niebla. 13/13 suites Debug; Release limpio con /W4. MKDD completó 400 campos en WARP y ya muestra
  a Lakitu, la nube y el semáforo con su color final. Sigue la tarea 6 (copias del EFB a textura).
- 2026-12-02 (2) — La tarea 6 de GameCube GX porta a la CPU el codificador EFB-a-RAM de Dolphin: los 13
  formatos de copia, filtro de copia, gamma, intensidad, media escala y copias de profundidad. 13/13
  suites Debug; Release limpio con /W4. MKDD completó 400 campos en WARP sin errores. Sigue la tarea 7
  (MKDD hasta la pantalla de título) y la revisión final de la rama.
- 2026-12-02 (3) — GameCube GX, tarea 7: MKDD llega a su pantalla de título en WARP sin correcciones
  nuevas (logos de Nintendo y Dolby, carga, intro en tiempo real, título con "PRESS START"). El runner
  tiene `--screenshot-every N`. Revisión final de la rama: sin críticos; se añadió el motivo de un
  dispositivo perdido en los errores de D3D11 y una prueba de culling con viewports reflejados; el
  culling y `frame_to_field` siguen a Dolphin. 13/13 suites Debug; Release limpio con /W4. Sigue:
  confirmar el título en ezyemu con la GPU real, fusionar en main, y texturas indirectas.
- 2026-12-02 (4) — El subproyecto 2 de GameCube (GX en Direct3D 11) se fusionó en `main` mediante el
  PR #21. Sigue: confirmar el título en ezyemu con la GPU real, y texturas indirectas.
- 2026-12-03 — GameCube GX: texturas indirectas hechas en la rama `gc/indirect` (diseño, plan, 4 tareas y revisión
  final con un revisor independiente; su punto importante, el `ASSERT(has_tex_coord)` de Dolphin, ya lanza `GxError`).
  La demo de carrera de MKDD corre y se dibuja hasta el campo 5400 sin paradas (Waluigi Stadium; registro en
  `docs/progress/2026-12-02-gamecube-mkdd-indirect.md`). 13/13 suites Debug; Release limpio con /W4 (hubo que borrar
  datos LTCG incrementales viejos de `ezy_gc_tests`). Commit local por pedido del usuario, sin push. Sigue: push y PR,
  menores de la revisión, y lo que pida MKDD después de pulsar Start.
- 2026-12-06 — `ezyemu` Release en `gc/indirect` mostró la intro y «PRESS START» en la GPU real,
  con unos 3–4 campos/s en la ventana. Las pulsaciones breves de Enter dejaron el título en pantalla.
  Queda comprobar la transición con Start mantenido en el mando o Enter mantenido en el teclado.
- 2026-12-09 — Gekko lee las instrucciones de MEM1 directamente tras traducir la dirección.
  En Waluigi Stadium (campos 4560–4800), dos parejas de corridas sin perfilador dieron
  +5,1 % y +9,9 % en campos/s con la caché de texturas optimizada localmente. Las 40 capturas
  y los 80 registros de contadores por corrida coincidieron. Las dos suites de GameCube
  pasan. Siguiente candidato de rendimiento: el despacho de eventos.
- 2026-12-09 (2) — Experimento de despacho de eventos en GameCube. Comprobar el límite
  del scheduler antes de llamar a dispatch_events redujo el tramo 4560–4800 de Waluigi
  Stadium de 85,68 s a 79,65 s (2,80 → 3,01 campos/s, +7,6 % en una pareja perfilada).
  El bucle y el despacho pasaron del 14,74 % al 8,76 % de las muestras del hilo principal.
  Cada corrida reprodujo las 40 capturas y los 80 registros de contadores de referencia.
  Pasaron las dos suites de GameCube. El parche y los resultados están guardados localmente
  en build/gc/dispatch-events-20261209/dispatch-events.patch y profile-comparison.csv.

- 2026-12-09 (3) — Integrado en gc/indirect el despacho condicional de eventos.
  Cuatro corridas alternadas sin perfilador reprodujeron las 40 capturas periódicas,
  la captura final y los 80 registros de contadores por corrida. En la pareja con la
  base más estable, Waluigi Stadium (4560–4800) pasó de 83,76 s a 77,90 s (+7,5 %
  en campos/s). La otra base tardó 106,16 s, frente a 78,35 s de la variante.

- 2026-12-09 (4) — Guardada en su propio commit la optimización de la caché de texturas.
  La revisión comprobó la comparación exacta de MEM1, los mipmaps y la TLUT cargada.

- 2026-12-09 (5) — Prueba en ezyemu Release con Direct3D 11 y el controlador AMD.
  Un Enter sostenido durante 90 campos abrió el aviso de tarjeta tras el título. Se
  continuó sin guardar, se eligió un jugador y contrarreloj, y se seleccionó Peach Beach
  con Mario, Luigi y el kart inicial. Se comprobó aceleración de 0 a 51 mph, dirección
  a ambos lados, deceleración y pausa/reanudación con Start. La prueba llegó al campo
  5982, todavía en la primera vuelta. Pasaron las dos suites de GameCube y la del frontend.
  Una copia de prueba aplicó los comandos al mapeo de teclado del frontend durante un
  número definido de campos. Comandos, capturas y registro en
  build/gc/mkdd-interactive-20261209/run/.

- 2026-12-12 — Revisión de `gc/indirect`: pasan las dos suites de GameCube y la del
  frontend en Debug. Windows detecta un mando por XInput. Queda probar la entrada
  por SDL en `ezyemu` y completar la vuelta. Una comparación puntual de `baseline`
  y `event-guard` de `build/gc/dispatch-events-20261209/` confirmó 80 registros de
  contadores, 40 BMP periódicos y el BMP final idénticos. Con cambios simulados en
  memoria, se detectó la diferencia de contadores en el campo 4560 y la de captura
  en el 4680.

- 2026-12-12 (2) — Implementado el comparador de corridas de GameCube en Rust.
  El runner ofrece `--stats-every` y `--screenshot-from`. El comparador reproduce
  la coincidencia de las corridas archivadas y detectó un BMP faltante en el campo 5
  al comparar dos corridas nuevas de MKDD con WARP en el intervalo 4–6.
  Pasaron las ocho pruebas de la CLI y las 13 suites Debug de CTest.
  Uso en `tools/gc_run_diff/README.md`.

- 2026-12-12 (3) — Contrarreloj en Peach Beach con Mario y Luigi en la copia
  de prueba Release de `ezyemu`. SDL detectó el mando Xbox One. La conducción
  usó la entrada programada del teclado. Tras caer al agua, el rescate detuvo
  la emulación al intentar el campo 6254 en el PC `0x800C210C`. XF `0x100E`
  habilita una luz para un vértice sin normal y falta reutilizar la última
  normal cargada. Comandos, capturas y registro en
  `build/gc/peach-lap-20261212-165833/`.

- 2026-12-12 (4) — El reintento de contrarreloj pasó el puerto y recorrió la
  playa. Al caer al agua cerca de la salida de la playa seguía en la primera
  vuelta, con 1:13.546 de carrera. El rescate reprodujo el error de XF `0x100E`
  en el mismo PC al intentar el campo 10244. Comandos, capturas y registro en
  `build/gc/peach-lap-retry-20261212/`. La copia de prueba permite iniciar
  la secuencia en otro campo con `start-field.txt`; la compilación normal
  de `ezyemu` no incluye ese control.

- 2026-12-12 (5) — Corregido el rescate de Lakitu. El FIFO conserva la última
  normal decodificada y XF aplica la matriz del vértice actual cuando la
  iluminación la necesita. La prueba del FIFO demuestra que se conserva entre
  dibujos y que se usa la matriz actual. Pasaron las suites Debug de GameCube
  y D3D11. La corrida Release de contrarreloj reprodujo la primera caída al
  agua, mostró el rescate y completó la vuelta de Peach Beach en **1:03.583**.
  `checkpoint-74-4536.bmp` muestra el rescate y `checkpoint-136-7603.bmp`
  muestra `LAP 2/3`. Los comandos, el registro y ambas capturas están en
  `build/gc/peach-lakitu-normal-20261212/`. La conducción usó entradas
  programadas de teclado. Se recompiló la versión Release normal de `ezyemu`.

- 2026-12-12 (6) — Prueba de controles en Contrarreloj de Peach Beach. SDL
  abrió el Xbox One físico y un mando virtual en la copia de prueba de
  `ezyemu`. Con el virtual, Start pausó y reanudó, A llevó el kart de 0 a
  29 mph, B lo frenó de 37 a 7 mph y el eje X izquierdo giró en ambos sentidos.
  La ventana quedó abierta y el juego pausado en la salida a 0 mph tras entregar
  el control físico. Evidencia en `build/gc/peach-physical-20261212/`.
  Los dos eventos de eje en el campo de entrega (4033) aparecieron al retirar
  el mando virtual y no cuentan como pulsaciones físicas verificadas.

- 2026-12-12 (7) — Punto de reanudación. La copia de prueba de `ezyemu`
  quedó abierta en Contrarreloj de Peach Beach, con el menú de pausa en
  «CONTINUE», el kart en la salida a 0 mph y el Xbox One detectado por SDL.
  `build/gc/peach-xbox-check-20261212-232248/smoke.log` separa el Xbox
  físico del dispositivo virtual por su identificador SDL. Al cierre no había
  eventos físicos tras la entrega del control en el campo 3090. Enfocar
  «EzyEmulator - GameCube», pulsar Start (☰), probar A y B y mover el stick
  izquierdo en ambos sentidos. Comprobar los eventos `Pad physical` de ese
  registro. La captura de la pausa es `checkpoint-43-3090.bmp` en la misma
  carpeta. La versión normal elige la consola por la extensión de la ROM o
  del disco. Aún no hay menú inicial de selección de consola.

- 2026-12-14 — Se volvió a abrir Contrarreloj de Peach Beach y se entregó
  el control en el menú de pausa, en la salida a 0 mph. SDL detectó el Xbox
  One. Durante la observación no se registraron pulsaciones físicas. El
  registro está en `build/gc/peach-xbox-check-20261214-000539/smoke.log`.

- 2026-12-14 — Medición de MKDD en `ezyemu` Release con la Radeon RX 570.
  El proceso cargó el controlador Direct3D de AMD y GX no recurrió a WARP.
  La ventana marcó 4 FPS al final de la intro y normalmente 5 FPS en el
  título, con algunas lecturas de 6. El contador avanzó del campo 3382 al
  3694 en unos 59 s (aprox. 5,3 campos/s) mientras se mostraba el título.
  Se midió el arranque y el título. El registro de las lecturas de la
  ventana y los módulos de gráficos están en
  `build/gc/frontend-hardware-check/20261214-140636/`.

- 2026-12-14 — Primeras optimizaciones de CPU para GameCube. `--gc-idle-skip`
  detecta la espera de MKDD en MEM1 mediante `lwz r0`, `cmplwi r0,0` y
  `beq`. Salta vueltas completas conservando el reloj, los contadores y
  el historial de PC. Se detiene antes de un evento o del decrementador.
  `--cpu-jit` prueba bloques enteros y saltos directos con el backend
  nativo compartido. Las dos opciones son experimentales.
  En el arranque a 60 campos, las tres variantes coinciden con el
  intérprete en contadores y cinco capturas. El JIT aislado fue más lento
  en esa prueba. Las cuatro suites Debug relevantes y los cinco casos
  enfocados pasaron. Registros en
  `build/gc/frontend-hardware-check/runner-20261214-145912/`.

- 2026-12-14 — Waluigi Stadium en `ezyemu` Release con la RX 570 por
  Direct3D 11. La referencia recorrió los campos 4572 a 4798 en 104,3 s
  (2,17 campos/s). Con solo `--gc-idle-skip`, los campos 4576 a 4820
  tomaron 65,0 s (3,75 campos/s). Las ventanas son cercanas y la mejora
  observada de alrededor del 73 % es aproximada. La barra pasó de 2–3 a
  4–5 FPS durante la demo. Registros en
  `build/gc/frontend-hardware-check/20261214-144620/` y
  `build/gc/frontend-hardware-check/20261214-151038/`. El perfil posterior
  de carrera apunta a Gekko, el muestreo de las copias de textura y las
  esperas de Direct3D como siguientes costes que medir.

- 2026-12-14 — Optimizadas las copias del EFB. El filtro reutiliza filas
  ya muestreadas y las copias de color de Direct3D 11 transfieren solo el
  rectángulo solicitado. Coincidieron 2.400 casos de muestreo, las
  lecturas de color y Z en cinco tamaños sobre la RX 570 y los contadores
  y 11 BMP del arranque de MKDD hasta el campo 600. Pasaron las cuatro
  suites Debug relevantes. En pruebas aisladas, el muestreo RGB8 de tres
  filas a 608×448 bajó de 22,35 a 2,42 ms y la lectura de color de 320×240
  bajó de 0,334 a 0,192 ms. Registros en `build/gc/efb-copy-evaluation/`.
  En la demo de Waluigi Stadium con `--gc-idle-skip` y la RX 570 física,
  la nueva versión avanzó 256 campos (4595–4851) en 59,39 s, 4,31
  campos/s frente a 3,75 en el intervalo cercano de la referencia.
  Es una mejora aproximada del 15 %, con una corrida por variante.
  El perfil nuevo conserva tiempo en el intérprete de Gekko y en las
  esperas de Direct3D. Evidencia en
  `build/gc/frontend-hardware-check/20261214-153333/`.

- 2026-12-14 — MKDD, Waluigi Stadium en la RX 570, ezy_gc_runner Release con
  `--fields 4850 --trace 0 --gc-idle-skip --stats-every 100 --screenshot race.bmp --screenshot-every 50 --screenshot-from 4300`.
  Medición por las fechas de escritura de los BMP 4600 y 4850, una pasada por variante.
  Antes 57,40 s (4,36 campos/s), ahora 45,74 s (5,47) con intérprete y
  48,23 s (5,18) con `--cpu-jit`. Coinciden los contadores y los 13 BMP.
  Resultados en `build/gc/gekko-speed/` con prefijos race, gpu y native.
  La aplicación usa salto de esperas por defecto y admite `--no-gc-idle-skip`.
  El JIT sigue opcional. Reconoce el mapa de 16 MiB del SDK, accesos enteros
  a MEM1, LR y CTR. Direct3D reutiliza espacio de vértices y constantes.
  La caché de texturas se indexa por dirección y limita el tamaño de los datos.
  Las 13 suites Debug pasaron. Las lecturas de EFB aún son síncronas.

- 2026-12-14 — JIT de Gekko con bloques encadenados, operaciones de punto
  flotante, Paired Singles con SIMD en x64 y múltiples escrituras protegidas
  por página. La aritmética compleja llama a las funciones de Gekko. Las
  cargas y escrituras psq directas requieren GQR flotante. Direct3D 11
  convierte el XFB a YUYV en la GPU y transfiere dos bytes por píxel.
  Map sigue sincronizando al escribir MEM1. En la misma prueba de Waluigi
  Stadium (4600–4850, una corrida cada una), el intérprete con la nueva
  conversión tardó 44,33 s y el JIT final 44,32 s, ambos 5,64 campos/s.
  El JIT inicial de esta tanda tardó 50,12 s. Con el mínimo de tres
  instrucciones y un límite de código de 64 MiB llegó a 31.421.581 bytes
  sin vaciar la caché. La opción `--dump-end` muestra las estadísticas.
  Los 13 BMP y los contadores coinciden con la referencia. Pasaron las
  13 suites Debug. Evidencia en `build/gc/gekko-speed/`, prefijos xfb,
  fpnative y longjit. El JIT continúa opcional porque el empate no
  demuestra una ventaja estable.

- **Fastmem, JIT x64 y perfil de carrera (14 dic 2026).** `--cpu-jit`
  activa también el acceso directo de datos del intérprete a los primeros
  16 MiB de MEM1 cuando la traducción y los permisos lo permiten. El JIT
  reutiliza registros dentro del bloque, compila más accesos indexados y
  con actualización, y comprueba límites y alineación antes de tocar RAM.
  Sin la opción se mantiene el bus para datos. Se conserva el salto de
  esperas verificado de GameCube.
  - Mario Kart Double Dash USA, Waluigi Stadium, D3D11 AMD, campos
    4601–4850. Tiempo entre las capturas 4600 y 4850, una pasada por modo
    sin perfilador. JIT anterior 44,32 s (5,64 campos/s), Fastmem + JIT
    43,20 s (5,79), Fastmem solo 48,74 s (5,13). El video es entrelazado.
    No se ha medido la presentación en ventana ni alcanzado 10 campos/s.
    El selector que vincula Fastmem al JIT se añadió después de esas
    pasadas. Se verificaron los dos modos finales hasta el campo 600.
  - Usar `ezy_gc_runner <disco> --cpu-jit --gc-idle-skip --trace 0 --fields 4850 --profile perfil.csv --profile-from 4601`.
    El perfilador altera el tiempo total. Mide bloques nativos en conjunto
    e instrucciones interpretadas por PC y palabra, incluidos eventos.
    `burst_calls` y `burst_ns` son el subconjunto que completó un envío
    de 32 bytes a la FIFO. El JIT pasó de 457,84 a 508,52 millones de
    instrucciones en el tramo (de 57,2 a 63,5 % de 800,68 millones).
  - De 15,86 s de stw interpretadas, 15,21 s coinciden con envíos a GX.
    Para stb son 4,46 de 5,13 s y para psq_st 2,03 de 3,01 s. Destacan
    las stw en 0x800C1F8C y 0x800C1F88. Separar el coste de run_cp,
    transformación, texturas, llamadas de dibujo y esperas D3D11 antes
    de cambiar la sincronización. Estos tiempos incluyen trabajo síncrono
    en CPU y no miden exclusivamente la GPU.
  - En `build/gc/gekko-speed/`, prefijos cost (perfil anterior), fastjit,
    fastint y burstjit (perfil nuevo). Consultar burstjit-ops.csv y
    burstjit-pcs.csv. Coinciden las 13 capturas y los 51 registros de
    referencia en cada pasada larga. Las 13 suites Debug pasaron.

- 2026-12-15 — GameCube, Waluigi Stadium, D3D11 por hardware. Se agrupan
  listas de triángulos contiguas con el mismo DrawState. Se envía el lote
  antes de cambiar de estado, reciclar el búfer, liberar texturas, leer o
  limpiar el EFB. Las 13 suites Debug pasaron. En las tres pasadas coinciden
  las 13 capturas y los 51 registros por pasada con burstjit.
  - En build/gc/gekko-speed/ quedaron gxstage (antes) y gxbatch (después).
    Mismo comando de ayer, sustituyendo el perfil de CPU por
    `--gx-profile-from 4601`. Tiempos inclusivos en ns. En 250 campos,
    2.036.736 dibujos pasaron a 57.113 envíos de triángulos. La referencia
    dedicó 17,32 s de 39,15 s a run_cp, incluidos 3,25 s de transformación,
    2,66 s de texturas, 2,90 s de dibujo y 3,94 s de copias. Los Map de
    lectura sumaron 2,21 s dentro de las copias. La segunda pasada tardó
    72,12 s, con el tiempo fuera de GX también duplicado. No extrapolar
    rendimiento entre pasadas separadas.
  - Control sin perfilador en gxpaired.log y gxpaired.exe (experimento
    local, retirado del runner normal). Cada grupo de ocho campos usó dos
    sin agrupar, cuatro agrupados y dos sin agrupar. Campos 4601–4848,
    31 grupos completos, sin contar el guardado de imágenes. Se excluyen
    los dos campos finales sin pareja. En 124 campos por modo, 18,996730 s
    frente a 18,170121 s, 6,53 frente a 6,82 campos/s (+4,55 %), 29/31
    grupos favorables. Campos vecinos, no una repetición del mismo campo.
    No se midió la presentación en ventana.

- 2026-12-16 — Transformación de posiciones SSE2 con matriz reutilizada por
  primitiva, canales y generadores preparados una vez y luces seleccionadas
  por máscara. La caché evita comparar de nuevo los bytes de texturas ya
  validadas durante la misma ejecución síncrona de run_cp. Cada entrada a
  run_cp y cada copia del EFB invalidan esa garantía. Se compara la paleta
  siempre. No extender esta garantía a lecturas asíncronas de MEM1.
  - Waluigi Stadium, build/gc/gekko-speed/gxxf.log, campos 4601–4850 con
    --cpu-jit --gc-idle-skip --gx-profile-from 4601. Una pasada en 33,95 s,
    7,36 campos/s. GX 12,47 s, transformación 1,98 s, texturas 0,84 s,
    copias 4,41 s. Falta comparación alternada para aislar la ganancia.
    13 BMP idénticos a burstjit y mismos 51 registros (los dos de Gekko
    aparecen antes en el log). 13 suites aprobadas y Release reconstruido.

- 2026-12-16 — GameCube en Waluigi Stadium, Mario Kart Double Dash USA,
  i7-4790 y RX 570. Se amplió el acceso rápido a los 24 MiB de MEM1 cuando
  los BAT lo permiten. El JIT comprueba el código vivo, encadena bloques y
  usa instrucciones de coma flotante del procesador con retorno al intérprete
  en casos especiales. El generador x64 simplifica constantes y saltos.
  - GX agrupa primitivas con el mismo formato en listas de visualización.
    `--gc-dual-core` activa un hilo para transformar vértices y dibujar.
    El hilo principal conserva las lecturas de MEM1 y sincroniza texturas,
    copias del EFB y fin de campo. El perfilado de GX usa la ruta síncrona.
    También se optimizaron el filtrado del EFB y la conversión YUV del VI.
  - Para repetir la medición, ejecutar desde Release
    `ezyemu.exe "<disco>" --cpu-jit --gc-dual-core --gc-idle-skip --gc-benchmark 4600 250`.
    En uso normal omitir `--gc-benchmark 4600 250`. Cada presentación medida
    corresponde a un campo NTSC entrelazado nuevo. El periodo de prueba
    abarca los campos 4601–4850 de la demostración automática, sin mando.
  - Mediciones intermedias en ventana en `build/gc/gekko-speed/` con
    versiones sucesivas del código. `window15.log` dio 10,76 fps en un hilo,
    `dualwindow15.log` dio 13,24 y `nativewindow15.log` dio 14,10 con dos.
    Los cambios entre versiones impiden atribuir toda la diferencia al hilo.
    `verify15.log` dio 13,86 campos/s sin ventana, con 13 capturas idénticas
    y 50 registros de control iguales a los de `burstjit`.
  - **Meta de unos 15 fps alcanzada en ventana**. La compilación Release
    normal con las conversiones de carga y guardado especializadas presentó
    250 campos en 16,5652 s, **15,0919 fps** según `finalwindow15.log`.
    Una pasada en esta escena. No garantiza 15 fps sostenidos en toda la
    carrera ni equivale a 15 fotogramas progresivos completos por segundo.
    El ejecutable medido tiene el mismo SHA-256 que el Release del lanzador
    local `build/gc/Mario Kart - JIT.cmd`. No se usó el perfil de MSVC,
    que quedó incompleto antes de llegar a la carrera.
  - Verificación final en `finalrun15.log` hasta el campo 4850 sin ventana.
    Los 13 BMP coinciden por SHA-256 con `burstjit`, al igual que las
    estadísticas de 49 campos y el total de instrucciones de espera omitidas.
    El reparto JIT/intérprete cambió. La tasa de 15,61 campos/s de esta
    prueba coincidió con el perfilado de otro proceso, así que usar la
    medición en ventana como referencia. 13/13 suites Debug aprobadas en
    `fullfinal15.log`.

## GameCube el 2026-12-16 · Texturas y objetivo de 30 fps

- En el lanzador local `build/gc/Mario Kart - JIT.cmd` se activó
  `--gc-anisotropic` junto a `--cpu-jit --gc-idle-skip --gc-dual-core`.
  El filtro anisotrópico 8× de D3D11 se aplica a texturas con filtrado lineal
  de ampliación y reducción y un intervalo de niveles de detalle. Se respetan
  las muestras puntuales y los niveles fijos. El frontend escala la imagen
  del XFB directamente al área 4:3 con interpolación lineal. Sin el parámetro
  se mantiene la presentación anterior.
- En `build/gc/gekko-speed/` se pueden comparar `finalrun15_4700.bmp`
  y `verify30_4700.bmp`. Fijarse en los anuncios del lateral izquierdo.
  Las capturas son del XFB de 608 × 448, antes de ampliarlo en la ventana.
- Se reutilizan búferes de vértices, transformación y copias del EFB.
  La cola recibe los vértices por intercambio. Se vectorizaron conversiones
  de texturas y se ampliaron las operaciones del JIT de Gekko. El código
  nativo devuelve la cantidad de instrucciones retiradas en cada salida.
  Los otros usuarios del JIT siguen recibiendo el índice de salida por defecto.
- Para medir la CPU y el dibujo en paralelo, el runner ya acepta
  `--gc-dual-core --gx-profile-from 4601`. Los tiempos son inclusivos.
  No sumar los tiempos del hilo de dibujo a los del productor. Los valores
  de enqueue y drain incluyen la espera de espacio y de finalización.
- Referencia intermedia en ventana con el filtro activo, `window30.log`.
  La demo de Waluigi Stadium presentó 650 campos a 15,83 campos/s de media.
  El percentil 95 fue 72,53 ms. El presupuesto para 30 es 33,33 ms por campo.
  `verify30` y `fast30` coincidieron en las 21 capturas y 54 registros de
  control, incluidos los contadores del juego y las esperas omitidas.

- `profile30.log`, campos 4601–4850 con GX en dos hilos, antes de las
  etiquetas de salida del JIT. De 15,51 s, run_cp ocupó 5,98 s, incluidas
  4.000 copias del EFB en 3,49 s. Dentro de las copias, 3.750 lecturas de
  textura ocuparon 2,76 s y 250 lecturas XFB, 0,16 s. Quedaron alrededor
  de 38 ms por campo fuera de run_cp. Ese resto incluye CPU, planificación,
  otros dispositivos y el propio runner. Fue una pasada instrumentada con
  trabajo concurrente, no una medición aislada del tiempo de Gekko.
- `tags30.log` y `verify30.log` coinciden en los 21 BMP por SHA-256 y 54
  registros de control hasta el campo 5250. Las 13 suites Debug pasaron en
  `teststags30.log`. En ventana, `finalwindow30.log` dio 15,79 campos/s con
  otra prueba en segundo plano. No atribuir variaciones pequeñas al JIT.
- `maptrial30.log`, experimento local retirado del código. Se alternaron
  64 consultas, 4096 consultas y Map directo en orden ABCCBA, 15 lecturas
  por turno, 41 grupos completos y 1230 lecturas por variante. Medias de
  789, 741 y 763 µs por lectura. Percentil 95 de las medias por grupo de
  889, 873 y 848 µs. Se dejó Map directo por su menor p95 en este ensayo
  y porque evita la espera activa. Los 12 BMP periódicos coinciden con
  `tags30`. Se repitieron y pasaron las dos suites GameCube y D3D11 tras
  el cambio en `directtest30.log`.

- **Resultado en ventana, sin otras pruebas en paralelo**, `directwindow30.log`.
  El Release del lanzador y el binario probado tienen el mismo SHA-256.
  Se presentaron 650 campos en 39,9565 s, **16,2677 campos/s** con filtrado
  8×. Tramos 4601–4850, 4851–5100 y 5101–5250 a 15,93, 16,75 y 16,06.
  Mediana 60,75 ms, p95 69,50 ms, p99 87,87 ms y máximo 125,84 ms.
  **0 de 650** intervalos entraron en 33,33 ms. Los 30 fps estables siguen
  pendientes. Es una sola pasada de la demo y se cuentan campos presentados,
  no fotogramas progresivos. No se cambió la frecuencia de la consola.

### Segunda ronda de rendimiento del 2026-12-16

- El muestreo de `build/gc/gekko-speed/probe31.log` muestra once copias
  consecutivas del mismo rectángulo de 2 × 2 a destinos distintos sin dibujo
  intermedio. D3D11 reutiliza los píxeles, invalida al dibujar o borrar y
  conserva las conversiones y escrituras de MEM1 por separado. En los campos
  4601–4850 se pasó de 3750 a 1250 llamadas a Map de texturas, manteniendo
  las 4000 copias solicitadas. `efbcache31.log` conserva las 12 capturas.
- El JIT de Gekko ya no enfría un bloque por una interrupción inminente.
  Compila hasta 64 instrucciones, agrupa los bucles de mantenimiento de caché
  sin efectos sobre RAM y respeta el contador CTR, los privilegios y el plazo
  del siguiente evento. En `chain31` coinciden 21 BMP y 54 registros de control
  con `tags30`. Se añadieron rotaciones y comparación de orden al generador
  x64 y se actualizó el intérprete de referencia de las pruebas aleatorias.
- El despacho conserva el código corto en la misma línea de caché. Se
  aceleraron las conversiones a doble precisión con verificación de los bits
  originales. La ruta excepcional y el intérprete comparten la conversión
  exacta de `common/float_bits.hpp`. En `widewindow32.log` se midieron
  20,20 campos/s en 650 campos. Pasaron las 13 suites en `widefinal32fulltest.log`.
- Las rutas I8 e IA8 procesan los bloques completos en paralelo. Los bordes
  recortados siguen la ruta escalar. El índice de contenido se calcula por
  palabras, manteniendo las comprobaciones de los bytes y la paleta. Las 21
  imágenes y 54 registros de `tex32` coinciden con `tags30`.
- D3D11 recuerda qué regiones de color y profundidad se pidieron entre dos
  dibujos y puede preparar ambas antes de la primera lectura. De los campos
  4851 a 5250, las llamadas a Map para texturas bajaron de 2000 a 1600.
  El tiempo inclusivo de copia fue similar, 2,68 s y 2,71 s. Los 21 BMP y
  54 registros de `gpu33` coinciden con `tags30`. En `gpuwindow33.log` la
  ventana dio 21,36 campos/s y p95 de 54,03 ms. Son pasadas independientes.
  Algunos ensayos de desarrollo compartieron equipo con otras pruebas.

- `simd33` valida hasta ocho instrucciones con una máscara SIMD cuando
  hay 32 bytes de RAM legibles. La comprobación escalar o variable cubre
  los límites. `compact34` devuelve el prefijo ejecutado y una marca para
  reconstruir PC y NPC en salidas secuenciales. `branch34` reutiliza el
  registro de condición hasta que una operación puede cambiarlo y calcula
  los saltos relativos desde el inicio del bloque. Al campo 4850, el JIT
  ocupó respectivamente 46.628.053, 36.084.191 y 35.588.209 bytes de código.
  Las tres versiones coinciden con las 21 capturas BMP de `tags30` y sus
  54 registros de control. Pasaron 13/13 suites en `branch34fulltest.log`.
- `branch34.log` sin ventana, campos 4601–4850, 22,41 campos/s. El tramo
  instrumentado 4851–5250 tardó 17,51 s, 43,78 ms por campo. De ellos,
  14,15 ms dentro de run_cp, incluidas lecturas EFB y XFB de 3,92 ms, y
  29,62 ms fuera del procesamiento de comandos. No sumar a esos tiempos el
  trabajo concurrente de transformación y dibujo.
- **Medición aislada en ventana** con filtro 8×, mismos parámetros y demo,
  `branchwindow34.log`, 650 campos presentados en 30,3861 s, **21,3913
  campos/s**. Por tramos 20,99, 22,08 y 20,97. Mediana 46,12 ms, p95
  54,31 ms, p99 70,37 ms, máximo 94,95 ms. Entraron 0/650 en 33,33 ms.
  El SHA-256 del ejecutable coincide con el Release del lanzador local.
  La reducción de código desde `gpuwindow33` apenas cambió la cadencia.
  Falta recortar 13,41 ms de media y 20,98 ms en p95 para 30 estables.

## Pendiente transversal solicitado el 2026-12-16

- [ ] Revisar el código repetido en todo el emulador, incluidas las zonas
  ajenas a los últimos cambios de GameCube. Empezar por el intérprete y el
  JIT, las conversiones de píxeles, las rutas de dibujo y las utilidades
  compartidas entre consolas. Identificar qué se ejecuta con frecuencia
  y qué duplicaciones son intencionadas por diferencias de hardware.
- [ ] Probar cada simplificación por separado. Comparar tiempos antes y
  después con la misma escena, configuración y equipo. Verificar imágenes,
  estado emulado y pruebas de las consolas afectadas. Documentar por separado
  los beneficios de mantenimiento y las mejoras de rendimiento medidas.

### GameCube, velocidad real y JIT de Gekko (2026-12-17)

- La ventana y el informe de GameCube muestran campos/s y porcentaje de
  velocidad. Cada paso avanza un campo NTSC de 1,001/60 s. Por tanto, 21
  campos/s equivalen al 35 % del ritmo real y 30 al 50 %. El 100 % exige
  unos 59,94 campos/s. Se mantienen el reloj, las interrupciones y el
  filtro anisotrópico 8× del lanzador local.
- En `build/gc/gekko-speed/`, `short35` permite encadenar bloques de una
  y dos instrucciones. `quant36` usa las conversiones del intérprete para
  psq con GQR1–7 si la transferencia completa cabe en RAM directa y la
  escritura no toca la página de código. GQR0 conserva la ruta de flotantes.
  Ambas versiones reproducen 21 BMP y 54 registros de `branch34` hasta el
  campo 5250. Los registros comparados son 53 líneas de estadísticas de
  campo y el contador de instrucciones de espera omitidas.
- `ops37` añade rlwnm, subfc y neg sin OE, cntlzw y mfmsr con comprobación
  de privilegio. Intérprete y JIT comparten la máscara de rotación.
  En los campos 669–672 del vídeo, los perfiles `movie35/36/37.csv`
  registraron 7.538.387, 1.610.901 y 1.030.900 instrucciones interpretadas.
  La instrumentación y la actividad simultánea impiden usar esos tiempos
  como medida de la carrera. Las cuatro pruebas nuevas pasaron con 84
  aserciones. Las 13 suites Debug pasaron en `full37test.log`.
- `ops37` reprodujo los 21 BMP por SHA-256, los 54 registros, los 20
  contadores de espera por captura y las 5 líneas de estado final de CPU,
  VI y DSP de `branch34`. Entre los campos 4601 y 5250 las instrucciones
  interpretadas bajaron de 95.925.923 a 32.170.401, pero las llamadas
  contadas por el JIT pasaron de 236.014.180 a 268.255.742. En los campos
  4851–5250 el tiempo apenas cambió, de 43,78 a 43,68 ms por campo.
  La segunda pasada coincidió con el calentamiento de la ventana. En el
  hilo productor se midieron 15,17 ms dentro de run_cp, incluidos 7,02 ms
  de copia del EFB y 4,33 ms de Map. Quedaron 28,51 ms fuera de run_cp.
- Ventana con filtro 8× y doble núcleo, demo de Waluigi Stadium,
  `--gc-benchmark 4600 650`. La referencia de hoy `basewindow35.log` dio
  20,60 campos/s con compilación durante parte de la prueba. La referencia
  aislada de ayer dio 21,39. En la primera pasada nueva `opswindow37.log`
  se midieron 25,41 campos/s (42,39 %), tramos a 36,57, 22,41 y 19,77,
  mediana de 44,07 ms, p95 de 51,94 ms y máximo de 195,05 ms.
  Cumplieron 33,33 ms solo 150/650. No extrapolar el primer tramo.
- La repetición en el mismo Release `repeatwindow37.log` no reprodujo el
  pico. Dio 21,63 campos/s (36,08 %), tramos a 21,52, 21,84 y 21,46,
  mediana de 45,38 ms, p95 de 54,24 ms, p99 de 71,20 ms y máximo de
  90,08 ms. Entraron 0/650 en 33,33 ms. En ambas ventanas las demás
  pruebas habían terminado antes del campo 4601. No hay evidencia de una
  mejora sostenida en carrera. Para llegar a 30 faltan 12,91 ms de media
  y 20,91 ms en p95 en la repetición. Próximo experimento sugerido:
  medir el coste de despacho por bloque y los saltos entre pares de bloques
  frecuentes en carrera, conservando la validación del código vivo y los
  plazos de los eventos.

### Enlaces entre bloques del JIT de Gekko (2026-12-17)

- El perfil temporal `build/gc/gekko-speed/probe38.log` observó los primeros
  18 millones de llamadas nativas muestreadas desde el campo 4601. De
  16.155.309 transiciones dentro de cadenas, 13.777.618 repitieron el último
  destino observado para el origen y 10.691.541 llegaron a bloques de hasta
  ocho instrucciones. El predictor de la sonda usó un índice por dirección,
  sujeto a colisiones. Los contadores de ciclos incluían instrumentación.
  Se retiró la sonda del código.
- Se descartó `link38`, que llamaba a una función para buscar el destino desde el epílogo x64
  y saltaba desde cada bloque. En la carrera enlazó 226.880.081 bloques.
  El runner midió 22,66 campos/s frente a 22,69 de `ops37`, con 42.489.788
  bytes de código frente a 39.313.300. La prueba corta de vídeo alternada
  en `runner37-link38-speed.txt` tampoco justificó ese coste. Fue concurrente
  con el calentamiento del runner. El backend x64 compartido quedó como estaba.
- `hot39` mantiene la ruta rápida en el bucle de Gekko. El destino anterior
  sirve solo para precargar datos. Se comprueban la dirección real, los
  bytes después de ejecutar el origen, los requisitos y los ciclos disponibles.
  El bit 1 de la etiqueta impide entrar por el enlace en un bloque frío.
  GQR0 se comprueba una vez por cadena. El contador `native links` de
  `--dump-end` mide entradas por la ruta rápida, no instrucciones retiradas.
  Entre los campos 4601 y 5250 hubo 230.830.898 entradas por esa ruta en
  268.255.742 bloques contabilizados (86,05 %), con 39.313.300 bytes de código.
- `link38` y `hot39` coinciden con `ops37` en 21 BMP por SHA-256, 54 registros
  de control y 27 líneas adicionales de contadores y estado final. La
  medición de `hot39` sin ventana (15,72 campos/s) coincidió con CTest y
  otro calentamiento. No usarla para estimar el rendimiento aislado.
  Pasaron las 13 suites Debug en `full39test.log`. Tras eliminar una
  advertencia de código inalcanzable en modo de traza, se volvieron a
  ejecutar las cuatro pruebas de enlaces (41 aserciones) y la suite GameCube.
- En ventana, filtro 8× y doble núcleo, los campos 4601–5250 dieron 22,3051
  campos/s en `hotwindow39.log` y 22,2150 en `finalwindow39.log`. En ambas
  mediciones el resto de las pruebas había terminado antes del campo 4601.
  La segunda se ejecutó sola desde el arranque con el Release del lanzador.
  Por tramos dio 21,83, 22,90 y 21,78 campos/s. Velocidad real 37,06 %.
  Mediana 44,75 ms, p95 52,15 ms, p99 60,17 ms y máximo 81,22 ms. Entraron
  0/650 en 33,33 ms en cada pasada. Frente a `repeatwindow37.log` (21,6255)
  la diferencia final fue +2,73 %. Son pocas pasadas y la primera corrida
  anterior de 25,41 no se reprodujo. Faltan 11,68 ms de media y 18,82 ms
  en p95 para 30 campos/s.

### GameCube, operaciones por pares y lectura de vértices (2026-12-17)

- El muestreo de la ventana anterior en `build/gc/gekko-speed/samples40.txt`
  dio 1381 muestras del hilo productor. Hubo 238 en GekkoJit::execute y
  279 sin símbolo. Se ve trabajo en los helpers de flotantes y en la lectura
  de atributos de GX. El enlace de las pruebas se solapó con el muestreo.
  No usar `profilewindow40.log` como referencia de rendimiento.
- El JIT procesa el redondeo y los indicadores de ambos valores juntos para
  la aritmética paired single y las operaciones fusionadas compatibles. Con
  NI conserva el signo y convierte a cero antes de reducir a simple precisión.
  Se mantiene la ruta exacta para empates de FMA, resultados no finitos y
  redondeos dirigidos. El test nuevo compara los dos valores del registro de destino,
  FPSCR y CR con el intérprete en 108 casos, con destino solapado y Rc.
- En `comparison40.txt` la prueba temporal del bucle de siete operaciones
  por pares y un salto alternó dos ejecutables Release en orden ABBA.
  Se midieron 24.576.000 instrucciones por ronda. En modo normal bajó
  de 353 a 310 ms y con NI de 521 a 332 ms. El runner `fp40` con este
  único cambio dio 24,15 campos/s entre capturas 4600 y 5250. El perfil
  de GX midió 14,84 ms por campo dentro de run_cp, incluidos 2,79 ms de
  carga de vértices. Conservar separados los tiempos del hilo de dibujo.
- GX calcula una vez por formato el tamaño de los atributos en memoria.
  Los vectores de floats se leen por palabras sin exigir alineación, sin
  escalar y sin tocar un cuarto componente en XYZ. La prueba aislada
  de 7.680.000 vértices XYZ, normal y ST con índices de 16 bits bajó de
  282 a 191 ms en `comparison41.txt`. Se retiraron ambas pruebas temporales.
  Los porcentajes de los bucles aislados no se extrapolan a la carrera.
- En una compilación incremental de Release, el test de lectura truncada
  de ST terminó en SIGSEGV. También se reprodujo tras cambiar el manejo del
  error. Tras el enlace completo con /LTCG y la prueba ampliada, se verificó
  la dirección y el tipo de atributo al truncar ST, y la excepción al truncar
  XYZ. No se aisló la causa del fallo de la versión intermedia. Pasaron las
  215 pruebas de GameCube en Release (12.725 comprobaciones) y las 13 suites
  en Debug. Tras separar las ramas escalar y por pares de FMA para evitar
  código inalcanzable, se repitió GameCube en Debug. Ver `release41test.log`,
  `full41test.log`, `fix41test.log` y `clean41build.log`.
- Las pasadas sin ventana `fp40` y `gx41` de los campos 4601–5250 usaron
  `--cpu-jit --gc-idle-skip --gc-dual-core --gc-anisotropic --trace 0` y
  `--gx-profile-from 4601`. Hubo otras tareas durante el calentamiento,
  ya terminadas al medir. En ambas coinciden con `hot39` los 21 BMP por
  SHA-256, 54 líneas de control, 26 de estado y 21 de contadores JIT.
  Con ambos cambios, `gx41` dio 24,86 campos/s y 40,22 ms por campo entre
  capturas. La carga de vértices bajó de 2,79 a 2,37 ms y run_cp de 14,84
  a 14,32 ms. De estos últimos, 6,26 ms corresponden a copias EFB, incluidos
  3,74 ms de Map de texturas y XFB. Son tiempos inclusivos en dos pasadas
  distintas. Quedaron unos 25,90 ms fuera de run_cp.
- En ventana aislada con el filtro 8× y doble núcleo, misma demo de
  Waluigi Stadium y `--gc-benchmark 4600 650`, `finalwindow41.log` dio
  22,935 campos/s (38,26 %), frente a 22,215 (37,06 %) de `finalwindow39.log`.
  El promedio mejoró un 3,24 % en esta pasada. Por tramos dio 22,65, 23,54
  y 22,45. Media 43,60 ms, mediana 42,69 y p95 50,77. Empeoraron el p99
  de 60,17 a 66,66 ms y el máximo de 81,22 a 91,58 ms. Entraron 0/650 en
  33,33 ms. Faltan 10,27 ms de media y 17,44 ms en p95 para 30 campos/s.
  SHA-256 del Release del lanzador verificado al iniciar la medición
  `0466650AAEC4B66D22CC15E3066E51E58599A4D9856C017823B772C3D562A35E`.
- La segunda pasada aislada del mismo binario, `repeatwindow41.log`, dio
  23,0281 campos/s (38,42 %). Por tramos dio 21,77, 24,96 y 22,31. Mediana
  42,95 ms, p95 51,39 ms, p99 63,30 ms y máximo 103,31 ms. Entraron 8/650
  en 33,33 ms. Las dos pasadas juntas dieron 22,98 campos/s y 38,34 % de
  velocidad, frente a 22,26 campos/s de las dos anteriores. El p99 empeoró
  en ambas pasadas nuevas. Medir los campos lentos por separado. Faltan
  10,18 ms de media para alcanzar la meta intermedia.

### GameCube, saltos relativos, lecturas EFB y velocidad (2026-12-20)

- Nueva meta simultánea de 80 % de velocidad y 30 imágenes por segundo
  estables. Un campo NTSC dura 1,001/60 s de juego. Al 80 % se necesitan
  47,95 campos/s, unos 20,85 ms por campo de media. Para los 30 fps se
  comprueba además si pasan más de 33,33 ms entre cambios de imagen.
  `--gc-benchmark` compara los píxeles del juego de presentaciones sucesivas
  antes de la interfaz de depuración y cuenta el intervalo final sin cambios.
  Mide los envíos a SDL. No mide el refresco físico del monitor.
- El JIT de Gekko devuelve el desplazamiento relativo y el número de
  instrucciones retiradas en la misma etiqueta de salida. Conserva la
  dirección de retorno, la validación de código vivo, los límites de ciclos
  y la ruta de PC dinámico para destinos indirectos. El generador x64
  combina rango y alineación, usa directamente la dirección física de
  32 bits y genera TEST para ciertas ramas y selecciones de bits. Se
  empaquetan las dos mitades de psq_st con SSE2. Al expandir flotantes,
  la ruta de conversión exacta preserva los registros volátiles solo al
  llamar a la función auxiliar.
- Las copias de texturas pueden tomar prestadas filas contiguas de la
  instantánea de Direct3D 11 hasta la siguiente operación del backend.
  Se conserva la copia por fila para recortes más estrechos. El codificador
  usa SSE2 en A8, RG8 y RGB565 con pruebas de destinos y pasos desalineados.
- En `build/gc/gekko-speed/` pasaron las 13 suites Debug de `full46test.log`
  y las tres de Release de `wide46test.log` (JIT, GameCube y Direct3D 11).
  `baseline42.log` con el ejecutable anterior dio 22,65 campos/s y 37,79 %
  en la demo de Waluigi Stadium con doble núcleo, espera rápida, filtro 8×
  y `--gc-benchmark 4600 650`. Mediana 43,48 ms, p95 55,10, p99 75,20
  y máximo 93,44. Entraron 2/650 en 33,33 ms. Las 650 imágenes cambiaron
  en la versión intermedia `branchwindow43`. Tanto esta última prueba
  como `gx44` coincidieron con compilaciones y no sirven de referencia de
  velocidad. En `guard42` y `gx44` coinciden los 21 BMP por SHA-256, 54
  registros de control, 26 de estado y 21 de contadores JIT con `gx41`,
  salvo el tamaño del código generado.
- `delta45` (saltos relativos) y `wide46` (también conversión de flotantes)
  repitieron esas cuatro comparaciones sin diferencias. El primer runner
  coincidió con otras tareas en el calentamiento y midió 24,77 campos/s
  en la carrera. El segundo se ejecutó solo y midió 25,53 campos/s
  (42,59 %) entre las capturas 4600 y 5250 frente a los 24,86 de `gx41`.
  En intervalos de 50 campos varió de 23,1 a 27,9. Código nativo final
  de 35.924.882 bytes frente a 39.313.300, sin vaciados de caché.
  Se mantuvieron los 230.830.898 enlaces de 268.255.742 bloques en el tramo.
- En `wide46` la media fue 39,17 ms por campo sin ventana. El tiempo de
  run_cp pasó de 14,32 a 13,64 ms. Dentro de run_cp, las copias EFB pasaron
  de 6,26 a 5,58 ms, de los cuales 3,79 fueron esperas de Map. Fuera de
  run_cp quedaron 25,53 ms frente a 25,90 en `gx41`. El perfil incluye
  instrumentación y capturas periódicas. El tiempo del hilo de dibujo
  se solapa con el del productor y no se suma a estos totales.
- Dos ejecuciones aisladas en ventana del mismo Release del lanzador,
  SHA-256 `9D168DBAB903CE4E4705E1F61A5344C8CFB2948F6630A42BB9EF1D839ACC3B99`.
  `finalwindow46.log` dio 23,46 imágenes/s y 39,14 % en 27,7088 s.
  Tramos de 22,70, 24,47 y 23,15. Mediana 41,99 ms, p95 51,58, p99
  61,16 y máximo 84,95. Entró 1/650 en 33,33 ms. `repeatwindow46.log`
  dio 23,74 imágenes/s y 39,60 % en 27,3845 s. Tramos de 23,07, 24,85
  y 23,13. Mediana 41,98 ms, p95 51,51, p99 66,06 y máximo 87,86.
  Entraron 22/650. En las dos pasadas cambiaron las 1.300 imágenes.
  Resultado conjunto de 23,60 imágenes/s y 39,37 % de velocidad en
  55,0933 s, un 4,16 % más de campos/s que en `baseline42` y un 2,68 %
  más que en las dos pasadas de la versión 41. Solo 23/1.300 en plazo.
  La media de 42,38 ms debe bajar un 50,8 % para el 80 % de velocidad.
  No se alcanzó ninguno de los dos objetivos.

### GameCube, despachador nativo y caché de registros (2026-12-20)

- En Windows x64 los bloques de Gekko pueden compartir una entrada de
  AsmJit. Los saltos pasan por una cola común en código nativo que
  valida el destino efectivo, sus bytes, sus requisitos y el presupuesto
  de ciclos. Se vuelve a C++ con la etiqueta de la última salida sin
  consumir. Se conserva la ruta anterior cuando falta el despachador.
  La dirección del último bloque se usa solo para precargar datos.
  N64 sigue usando el convenio de llamadas original.
- LR permanece en R12D durante la cadena. Ninguna función auxiliar
  actual lee o escribe LR. Si se añade una que lo haga habrá que
  sincronizarlo antes y después de la llamada. Los registros enteros
  modificados se escriben antes de accesos con comprobaciones, saltos
  y fin de bloque. La comprobación de instrucciones usa AVX2 si está
  disponible y SSE2 en los demás equipos x64. Una comparación de 256
  bits cubre ocho palabras de Gekko en un solo hilo.
- En `build/gc/gekko-speed/` las variantes `thread47rel`, `cache48` y
  `avx49` coincidieron con `wide46` en 21 BMP, 54 registros de control,
  26 de estado y 21 de contadores de JIT, salvo el tamaño del código.
  La herramienta Rust `tools/gc_run_diff` comparó los 53 registros de
  campo y los 21 BMP. Su ejemplo nuevo `jit_range` mide el tramo entre
  las capturas 4600 y 5250. Pasaron las 8 pruebas de CLI y las 2 del
  ejemplo en `rust48tests.log`.
- En las tres variantes hubo 230.825.383 enlaces sin volver a C++ de
  un total de 230.830.898 enlaces rápidos en 268.255.742 bloques.
  Cubren el 86,05 % de los bloques. Sin ventana se midieron 25,43,
  25,15 y 25,26 campos/s respectivamente frente a 25,53 en `wide46`.
  El tiempo fuera de run_cp fue 25,40, 25,49 y 25,26 ms por campo
  frente a 25,53. La última prueba coincidió con Debug limitado a
  un procesador lógico. Estas diferencias no demuestran una mejora
  sostenida. El código generado bajó de 35.924.882 a 35.319.512 bytes.
- En `full49test.log` pasaron 12 de las 13 suites. Al compartir un solo
  procesador lógico con otras tres, ezy_n64_threaded_tests superó los
  120 s. En `retry49test.log` pasó sola en 24,87 s con el mismo límite.
  En esta máquina usar pruebas en serie y prioridad baja.
- `low49test.log` pasó JIT y GameCube en Release. En `window49.log`
  el ejecutable del lanzador, SHA-256
  `72A9F03B01F739D4CC227DA3FEF1D2C632792223DCA066F112F8279D23B726F4`,
  se midió a prioridad inferior a la normal, sin compilaciones ni pruebas
  simultáneas, en Waluigi Stadium con filtro 8×, doble núcleo, espera
  rápida y `--gc-benchmark 4600 650`. Las 650 imágenes cambiaron en
  27,0032 s. Media de 24,07 imágenes/s y 40,16 % de velocidad, frente
  a 23,60 y 39,37 % en las dos pasadas de la versión 46. Tramos de
  23,51, 24,97 y 23,59. Media de 41,54 ms, mediana 41,04, p95 49,55,
  p99 58,64 y máximo 84,14. Entró 1/650 en 33,33 ms. Solo se midió
  una carrera en ventana en esta versión. No atribuir la diferencia
  a un cambio concreto ni considerarla ganancia estable.

### GameCube, enlaces, páginas de código y FIFO (2026-12-21)

- El JIT x64 prepara la entrada de despacho de los saltos estáticos. Valida
  dirección, modo, requisitos, ciclos y generación de página antes de saltar.
  Con seguimiento activo, toda ruta que escriba MEM1 debe avisar a Mem1Writes
  o actualizar las generaciones desde el código nativo. Al inicio del campo
  se renueva la validación por posibles cambios externos al span. El JIT
  independiente sigue comparando bytes. La salida de un acceso fuera de
  RAM puede agrupar stb/stw al puerto de GX hasta antes de completar 32 bytes.
- En build/gc/gekko-speed/phase123/run.log, campos 4601–5250, se contaron
  60.370.232 enlaces por la ruta estática y 17.129.014 escrituras parciales.
  Pasos fuera del JIT y de las esperas omitidas de 32.170.401 a 14.801.893.
  Código de 35.319.512 a 39.314.656 bytes, sin vaciar la caché. Con perfil
  GX, 26,22 campos/s frente a 25,26 de avx49. Coincidieron los 53 registros,
  los 21 BMP y las cinco líneas de estado final. Tras fallos en GameCube y
  N64 con enlace incremental, pasaron las 13 suites principales en Release
  con enlace completo /LTCG. Ver phase123full.log y phase123tests.log.
- En ventana, doble núcleo, filtro 8×, espera rápida y --gc-benchmark 4600 650,
  research49-dual.log midió 24,75 campos/s y research49-single.log 20,69
  sin doble núcleo. Con las tres fases, phase123-repeat-dual.log midió 26,05
  campos/s (43,45 %), media 38,39 ms, p95 43,59, p99 46,75 y máximo 63,13.
  Tramos de 26,63, 26,41 y 24,58. Cambiaron 650/650 imágenes y 4/650
  entraron en 33,33 ms. Se detectó un mando Xbox en esta pasada. Se excluyó
  la ventana cerrada durante el calentamiento. Una pasada completa por
  configuración, +5,24 % frente al doble núcleo anterior. Repetir para
  estimar variación. SHA-256 de ezyemu.exe tras el enlace completo
  60FCBC16C249A71F93566D20D2ED44A815FF1E1D9B4954EC6BE138A78606835A.

### GameCube · Fase 4 del JIT, 2026-12-21

- Se compilaron directamente las escrituras stfs y psq_st de flotantes
  en MEM1 y se evitó marcar dos veces una página para la misma escritura.
  En el bucle aislado bajó el tiempo por escritura entre 44,0 y 49,8 %.
- En ventana A–B–B–A, 24,48 → 24,61 campos/s (+0,54 %). La variación
  entre pasadas fue mayor que el cambio. En B solo 36 de 1300 imágenes
  cumplieron 33,33 ms. El código generado creció un 7,1 % sin vaciados.
  Pasaron las 13 suites principales y coincidieron 53 filas y 21 BMP.
  Ver docs/performance/2026-12-21-gamecube-waluigi.md y los archivos
  de build/gc/gekko-speed/phase4/. Falta confirmar la ganancia global.

### GameCube · Fase 5, copias asíncronas (2026-12-21)

- `--gc-async-copies` (desactivada por defecto) deja las copias EFB/XFB en la
  GPU hasta que algo accede a sus páginas de MEM1. Coincide con la fase 4 en
  21 BMP, contadores y estado final. Pasaron las 13 suites en Release.
- En ventana A–B–B–A: 20,73 / 24,95 / 23,36 / 24,52 campos/s. A1 y A2 difieren
  más que A y B, así que la mejora no está confirmada. Los datos del juego que
  comparten página con las copias obligan a leer 14.443 de 19.635. Falta
  evitar proteger esas páginas compartidas. Ver el informe de rendimiento y
  build/gc/gekko-speed/phase5/.

- 2026-12-22: segunda versión, sin proteger las páginas que las copias
  grandes comparten con datos del juego. En ventana A–B–B–A, 26,00 → 29,17
  campos/s (+12,2 %, 48,7 % de velocidad), p99 y máximos mejores en las dos
  pasadas. Mismos BMP, contadores y estado final que la fase 4. Límite: los
  bordes de esas copias pueden leerse antiguos hasta dos fines de campo.
  Probar otros circuitos y una carrera jugada antes de activarla por defecto.
- El LTCG incremental volvió a compilar mal ezy_gc_tests. Borrar los .iobj y
  .ipdb de Release y enlazar con _LINK_=/LTCG antes de medir.

### GameCube · Fases 6 y 7 (2026-12-22)

- Fase 6: bucles especializados para los formatos de vértice habituales.
  load_vertices 2,45 → 2,21 ms por campo, resultado idéntico a la fase 4.
- Fase 7: los tirones de la carrera eran sobre todo shaders nuevos. Caché en
  disco (--gc-shader-cache, activa por defecto). p99 de 49 a 44 ms y máximo
  de 75 a 49–60 ms. La primera aparición de cada efecto aún da un tirón.
- --gc-field-log reparte el tiempo de cada campo. Usarlo antes de optimizar.
- En ventana, 28,74 campos/s (48 %). Siguiente: convertir el XFB en la GPU
  (2,7 ms), las esperas de las copias de 2×2 (2,45 ms) y las cadenas JIT.
  Compilar los shaders en paralelo suavizaría la primera pasada.

### GameCube · Fase 8, meta del 80 % alcanzada en la demo (2026-12-23)

- Waluigi Stadium en ventana, F–H–H–F: de 29 a 52,4 y 52,8 campos/s (87–88 %
  de velocidad), con 649 y 650 de 650 imágenes en 33,33 ms o menos. Requiere
  `--cpu-jit --gc-dual-core --gc-anisotropic --gc-async-copies`.
- Imagen final en la GPU, enlaces directos entre bloques JIT, coma flotante y
  FIFO en línea, código frío aparte y copias/borrados/texturas en la cola de
  dibujo. Mismas 21 capturas, contadores y estado final que la fase 6.
- Solo está medida esta demo. Las copias asíncronas siguen desactivadas por
  defecto hasta probar otros circuitos y una carrera jugada con mando.
- El vídeo de introducción (campos 600–3300) sigue lento, a unos 17–18
  campos/s (56 ms de CPU por campo). No se ha perfilado.

### GameCube · Fase 9, velocidad completa en las carreras (2026-12-23)

- En ventana: Waluigi Stadium 99,8 y 99,7 % (1300 de 1300 imágenes a tiempo),
  segunda carrera de la demostración 99,2 %, pantalla partida 96,5–97,9 %,
  introducción 85 % (antes ~28 %). Mismas opciones que en la fase 8.
- Un hilo interpreta los comandos gráficos, dos preparan los vértices y otro
  dibuja. JIT con caché bloqueada, ráfagas del FIFO, dcbz, divisiones, mtmsr y
  la llamada al sistema del SDK. Mismas 39 capturas y contadores que antes.
- El usuario jugó con la fase 8 y le fue «muy bien», sin decir en qué circuito.
- Medir sin otros programas pesados abiertos: la aplicación de Claude y el
  navegador llegaron a usar casi 3 de los 4 núcleos y falseaban las cifras.
  No bajar la prioridad del emulador al medir.

## Pendientes al retomar GameCube

1. Una carrera larga jugada con mando y otros circuitos, vigilando parpadeos
   o texturas erróneas. Si va bien, activar por defecto `--cpu-jit`,
   `--gc-dual-core`, `--gc-anisotropic` y `--gc-async-copies`.
   Medir con `--gc-benchmark 4600 1300` (7200 la segunda carrera, 10000 la
   pantalla partida) y repartir el tiempo con `--gc-field-log`.
2. Margen para la pantalla partida y la introducción. Lo que más pesa es el
   código JIT del juego: mantener los registros de coma flotante en XMM entre
   operaciones y fundir comparación y salto son los siguientes candidatos.
3. Tarjeta de memoria.
4. Repetir la vuelta de contrarreloj con un mando físico y comprobar Start,
   A/B y el stick izquierdo mediante SDL.

- 2026-12-23 — El usuario jugó MKDD en la ventana con el mando Xbox One y las
  cuatro opciones (`--cpu-jit --gc-dual-core --gc-anisotropic --gc-async-copies`):
  informa de 60 campos/s estables, 100 % de velocidad y buena imagen. El
  emulador cerró con código 0. No consta qué circuito ni cuánto duró, y no se
  probó F5. Siguiente: decidir si las cuatro opciones pasan a estar activas
  por defecto.
- 2026-12-23 — Primera prueba con otro juego: Spider-Man 2 USA (`GK2E52`).
  ezyemu lo abre y se detiene a las 10.313.881 instrucciones, sin imagen:
  `mtspr` a SDR1 (SPR 25) en 0x802CE150. Falta, por orden:
  1. Memoria virtual del Gekko: SDR1, tablas de páginas, `tlbie` (7 en el
     ejecutable) y excepciones DSI/ISI de página. Hoy solo hay BAT, y el JIT
     accede a memoria suponiendo los BAT del SDK.
  2. Microcódigo de audio AX: el juego enlaza AX del SDK, y `Dsp` solo acepta
     el CRC del microcódigo de MKDD (`BusError` con cualquier otro).
  Después de eso no se sabe qué más pedirá (vídeos H4M, funciones de GX).

### GameCube · Fase 10, un emulador de la consola y no de un juego (2026-12-23)

El usuario pide que funcione cualquier juego de GameCube que descargue. Desde
ahora cada pieza se programa para toda la consola. Spider-Man 2 USA pasó de
detenerse sin imagen a jugarse: vídeos, menús, ciudad y capítulo 1.

- **Memoria virtual del Gekko:** SDR1, segmentos, tabla de páginas con bits R
  y C, protección y TLB de 64 conjuntos y 2 vías (`Gekko::page_lookup`).
- **Sonido AX** (`dsp_ax.*`): el microcódigo del SDK, mezclado en C++ (7 CRC).
  Lo que reproduce la DMA del AI sale ya por los altavoces en ezyemu. Usa una
  interpolación cúbica en lugar de la tabla de la ROM del DSP y no aplica el
  retardo entre oídos (ITD).
- **Modo tolerante** (`Omissions`): en ezyemu siempre, en el runner con
  `--tolerant`. Un efecto o registro sin modelar se salta y se anota en
  stderr. Sin él se detiene, como necesitan las pruebas.
- **Líneas y puntos** (`gx::widen`) y rangos de profundidad de más de 2^24.
- **JIT:** cualquier redondeo de FPSCR (Spider-Man 2 trunca: `RN=1`), accesos
  por páginas u otros BAT sin salir (`Context::far_ram`), GQR1–7, `mtcrf` y
  `mcrf`. La carga de la ciudad bajó de 152 a 27 ms por campo.
- Runner: `--wav`, `--press campo:botones[:campos]`, `--tolerant`. **No medir
  con `--trace` mayor que 0: desactiva los enlaces entre bloques** (de 7 a 76 ms).

Velocidad sin ventana de Spider-Man 2: título 2,5 ms por campo, vídeos 7,
ciudad 23–29 (el 100 % son 16,7). En la ciudad, 12,4 ms son código JIT y 9,2
una espera al hilo de gráficos en la escritura de CP_CTRL (0x80387430), que el
juego hace una vez por campo para mover su punto de parada del FIFO.

Pendientes, por orden sugerido:
1. **Sonido de MKDD y de los juegos de Nintendo EAD:** `dsp_zelda` contesta
   los mensajes pero no mezcla, y solo acepta el CRC de MKDD. Faltan Wind
   Waker, Twilight Princess, Sunshine, Luigi's Mansion y Pikmin (CRC en
   UCodes.cpp de Dolphin). **MKDD sigue sin sonido.**
2. Quitar la espera de CP_CTRL y las copias EFB que Spider-Man 2 lee de vuelta
   (13.601 de 16.758 escritas a MEM1).
3. Tarjeta de memoria (Spider-Man 2 avisa de que no hay) y, con ella, el
   microcódigo CARD.
4. Lo que hoy se salta: z freeze, ajuste de rango de la niebla, formatos EFB
   Z24, emboss, binormales, texturas precargadas en TMEM, acceso de la CPU al
   EFB, bounding box. PAL, 240p, progresivo y audio en streaming (DTK).
5. Probar más juegos: el usuario los guarda en `E:\Rom nintendo\gamecube`.

### GameCube · Fase 11, tres juegos más probados por el usuario (2026-12-23)

Lo que dijo el usuario tras jugar: Spider-Man 2 va a 25–28 campos/s (40 %) en
la ciudad, menos que lo medido sin ventana; Mario Sunshine va bien de
velocidad (28 minutos sin fallos) pero con poco detalle; Dave Mirra BMX 2 se
detuvo en el parque y bajaba de 100 a 40 % en algunas zonas.

- **Sunshine arranca:** protocolo de las otras versiones del microcódigo de
  Nintendo (`dsp_zelda`, 8 CRC, sin mezclar aún) y una tipografía propia en
  lugar de la de la BIOS (`ipl_font`). Las versiones «light» (Luigi's Mansion,
  Pikmin, Animal Crossing), Wind Waker y Twilight Princess solo tienen pruebas
  unitarias.
- **Parada de Dave Mirra:** al desbordarse una lista escrita por la tubería, el
  puntero del PI (0x14) tiene que leer con el bit 26 puesto; el juego
  descarta entonces la lista. Dolphin tampoco lo hace.
- **Cuelgue y caída intermitentes** (desde la fase 9): con la cola de dibujo
  llena, una tanda podía prepararse dos veces. `DrawQueue::next_raw_` ya no se
  queda atrás. Además `read_copy`, `read_back` y `read_xfb` usaban el contexto
  de D3D11 fuera del hilo de dibujo.
- **Bajones de Dave Mirra:** unas 7.400 listas diminutas por campo sin cambiar
  de estado. `State::version()`, estado compartido y tandas unidas: de 25–31 a
  10–16 ms por campo en el parque.
- **Resolución:** `--gc-scale N` (1 a 4; incluye `--gc-async-copies`). Con 3, lo
  que lee el juego es igual que a 1×. Mario Kart en ventana: 99,2 % a 1× y a 3×.
  Los vídeos grabados del juego no mejoran.
- **F11** o `--full-screen`: solo la imagen. Esc sale primero de ahí.
- Para cazar fallos entre hilos: `phase10/diagbuild.sh` (vuelca pilas y cola al
  caer o colgarse) y `stress.sh`, tres partidas a la vez.

Siguen los pendientes de la fase 10. Sunshine pide además contadores de
píxeles del PE (0x18–0x2E) y leer el EFB desde la CPU; hoy leen 0.

### GameCube · Fase 12, el sonido de Nintendo (2026-12-23)

El usuario jugó Dave Mirra BMX 2 a 3×: «se mira súper mejor». Pidió el sonido
de Mario Kart y Sunshine.

- **`dsp_zelda_mixer`**: mezcla las voces del microcódigo «Zelda» (AFC, PCM,
  ondas, flujos de MEM1, filtros, rampas, posición y cuatro reverberaciones)
  a medida que la CPU las sincroniza. Mario Kart suena en menús y carrera;
  Sunshine, hasta la parte jugable. En ventana, carrera a 3×: 100 %.
- Diferencias a propósito con Dolphin: lo que suena detrás no se pierde (allí
  se descarta) y el eco trasero usa los coeficientes con signo de Pro Logic II.
- Sin hacer: el filtro FIR variable y los filtros por campo de Twilight
  Princess. Wind Waker, Twilight Princess, Pikmin y Luigi's Mansion solo
  tienen pruebas unitarias.
- **Un juego puede reiniciarse a sí mismo** (Dave Mirra al elegir «Exit to
  main menu»). Lee del disco el final del apploader, lo ejecuta en 0x81300000
  y este borra su propia memoria con `dcbz` antes de saltar al juego: en la
  consola el bucle sigue en la caché de instrucciones. `Gekko::
  keep_fetched_line` guarda las líneas cercanas al PC que se borran así, y una
  instrucción de ceros se busca ahí. Con las mismas pulsaciones, antes paraba
  en 0x81300598; ahora vuelve al menú y entra otra vez al parque
  (`phase10/quit.sh`).
- **Opciones rápidas por defecto en GameCube** (lo pidió el usuario): basta
  `ezyemu juego.iso`. Equivale a `--cpu-jit --gc-dual-core --gc-idle-skip
  --gc-anisotropic --gc-async-copies --gc-scale 3`; cada una se apaga con su
  `--no-…`. En N64, `--cpu-jit` sigue apagado. Si el PC no admite una, avisa y
  sigue sin ella. El runner no cambia: allí hay que nombrarlas. El vídeo de
  introducción de Mario Kart va al 80 % en ventana (la carrera, al 100 %).

### GameCube · Fase 13, la tarjeta de memoria (2026-12-23)

- **Ranura A** (`memory_card`, `exi`): tarjeta de 251 bloques con sus órdenes,
  tiempos e interrupciones; el identificador va en la SRAM, así los juegos no
  piden desbloquearla ni formatearla. La ranura B sigue vacía.
- **Archivo por juego** (`card_file`): `<disco>.card.raw` junto al `.iso`, en el
  formato «raw» de Dolphin. Se escribe un segundo después de que el juego
  termine de guardar, y al cerrar; se sustituye entero, y lo que había al
  empezar queda en `.bak`. `--gc-card <archivo|off>` en ezyemu, `--card` en el
  runner. Con `--gc-benchmark` no hay tarjeta.
- Probado: Mario Kart y Dave Mirra guardan y, en otro arranque, recuperan;
  Sunshine crea su archivo, también en la ventana. Spider-Man 2 la acepta,
  pero no se ha guardado con él. Sin probar: F5 con partida guardada.
- **Pendiente, diseño de la interfaz:** el usuario quiere una pantalla de inicio
  con biblioteca y elección de consola, diseñada en Stitch y en un worktree
  aparte. La sesión espera a que confíe en el repositorio en la app.
- **Pendiente, Mario Sunshine va lento en Ciudad Delfino** (lo vio el usuario el
  2026-12-23, en ventana, con las opciones por defecto): bajón grande de
  velocidad al llegar a la ciudad. Pidió dejarlo para luego. Sin medir aún:
  empezar por reproducirlo con el runner y ver qué lo frena. En esa partida
  el juego leyó los contadores de píxeles del PE (0x18–0x2E) y el EFB desde
  la CPU, que siguen sin modelar; no se sabe si tiene relación.
- Mejoras aplazadas por el usuario ese día: esas dos funciones gráficas.
- **Dave Mirra BMX 2:** el usuario dice que iba bien de velocidad. No guardó
  partida ni dijo si salió al menú. Al arrancar iba al 76–83 % en ventana.
- **Pendiente, Spider-Man 2** (lento en la ciudad) y detalles gráficos de los
  cuatro juegos de GameCube. El usuario los deja para luego.

#### Juegos de prueba propuestos al usuario (2026-12-23)

Los consigue él; discos de GameCube en versión USA. En negrita, por dónde empezar.

- **GameCube:** **Wind Waker**, **Super Smash Bros. Melee**, **Luigi's Mansion**,
  Metroid Prime, Twilight Princess, F-Zero GX, Resident Evil 4, Animal
  Crossing, Paper Mario: The Thousand-Year Door, Sonic Adventure 2: Battle.
- **GBA:** **Pokémon Emerald**, **The Minish Cap**, **Mario Kart: Super
  Circuit**, Metroid Fusion, Golden Sun, Super Mario Advance 4, Castlevania:
  Aria of Sorrow, Advance Wars, Kirby: Nightmare in Dream Land, V-Rally 3.
- **N64:** **Super Mario 64**, **Star Fox 64**, **Ocarina of Time**, GoldenEye
  007, Banjo-Kazooie, F-Zero X, Super Smash Bros., Paper Mario, Donkey Kong
  64, Wave Race 64.
- N64 ya guarda en SRAM, FlashRAM, EEPROM de 4 y 16 Kbit y Controller Pak
  (2026-12-24). Siguen faltando las texturas YUV y el Rumble Pak.

### 2026-12-24 (madrugada) — Guardado de N64 y prueba de 12 juegos

El usuario se fue a dormir y dejó 4 juegos de GBA, 5 de N64 y 3 de GameCube. Los
zip se extrajeron junto a los originales, cada uno en su carpeta (los de GameCube
eran 7z con nombre `.zip`). Ningún juego se probó a mano: todo con pulsaciones
automáticas de los runners (`--press`, y `--save`/`--saves`/`--card`).

**Hecho (rama `gc/indirect`):**
- **N64, guardado:** `cart_save.*` (SRAM, FlashRAM) y `pif.*` (EEPROM de 16 Kbit,
  Controller Pak, desafío del CIC 6105). El tipo sale del ID del cartucho.
  Archivos junto a la ROM: `.eep`, `.sra`, `.fla`, `.mpk`.
- **N64, arranque del CIC 6105:** Ocarina of Time y Donkey Kong 64 no arrancaban.
  Faltaban el código del IPL2 en IMEM, dos registros y el tiempo de leer el
  semáforo desde el RSP.
- **N64, comparar denormales** ya no lanza excepción (Donkey Kong 64 se paraba al
  entrar al menú). n64-systemtest pasa de 737 a **449 fallos** de 3721.
- **N64, gráficos:** texturas RGBA32, rectángulos girados, «color on coverage»
  (la línea diagonal de Mario 64), imágenes de 8 bits, rectángulos con
  profundidad.
- **N64, velocidad:** el JIT de CPU ejecuta código que pasa por la TLB (GoldenEye:
  arranque 8 → 40 campos/s, jugando 5 → 15) y no recompila si solo cambian datos
  de la misma página (Ocarina, 35 → 46). `--cpu-jit` queda activado por defecto.
- **GB y GBA con mando** (antes solo teclado).
- **GameCube:** modos analógicos del mando 0-7 (Luigi's Mansion no arrancaba),
  ajuste de rango de la niebla (Twilight Princess dejaba dibujos fuera) y
  coordenadas de relieve o emboss (Luigi's Mansion).

**Resultado de cada juego:**
| Juego | Hasta dónde llegó | Velocidad |
|---|---|---|
| Minish Cap, Metroid Fusion, Pokémon Emerald, Ultra Violet | intro y primeros minutos | 2x o más sin ventana |
| Super Mario 64 | castillo | ~45-58 campos/s de 60 |
| Star Fox 64 | intro de Corneria | ~45 |
| Ocarina of Time | nombre, partida e inicio de la historia | ~35-50 |
| Donkey Kong 64 | menú e intro | ~25-50 |
| GoldenEye 007 | primera misión | ~10-15 |
| Luigi's Mansion | paseando por la mansión | 100-160 % a 3x |
| Smash Bros. Melee | combate completo | 110-140 % a 3x (54-90 % los primeros 10 s, al crear shaders) |
| Twilight Princess | Link en Ordon, menús, partida creada | 110-140 % a 3x |

Comprobado: Release 255/255, Debug 13/13 y las
20 imágenes de la carrera de Mario Kart Double Dash idénticas.

**Pendiente:**
- [ ] **N64 más rápido:** es lo que más se nota. GoldenEye va al 20-25 %. El tiempo
      se va en el RSP interpretado y en esperar al RDP por software; el camino es
      HLE de F3D/F3DEX2 o un RDP en la GPU. El JIT del RSP apenas cambia nada.
- [x] N64: puntos de color en bordes (horizonte de Ocarina, borde de Mario 64) (hecho el 2026-12-24).
- [x] Spider-Man (N64) se ve oscuro en textos y escenas (hecho el 2026-12-24).
- [ ] GameCube: lectura del EFB por la CPU (brillo del sol en Twilight Princess).
- [ ] Que el usuario pruebe con su mando los 12 juegos, sobre todo sonido.

### 2026-12-24 — Interfaz unida, portadas reales e icono

- **Interfaz** (inicio, biblioteca, buscar, ajustes, pausa, partidas) unida a
  `gc/indirect`. `ezyemu` sin argumentos la abre.
- **Portadas reales** (`cover_art`): se bajan solas de `libretro-thumbnails` por el
  nombre del archivo y quedan en `%APPDATA%/ezyemu/covers`. Se apaga en Ajustes >
  General. De los 19 juegos del usuario llegaron 18; Ultra Violet (hack) no está.
  Cada caja conserva su forma. Diseño: `docs/superpowers/specs/2026-12-24-covers-and-icon-design.md`.
- **Icono** del programa, la ventana y la barra: `tools/make_icon.py` lo dibuja.
- **N64:** una lista nueva del RDP espera a que acabe la que se está leyendo
  (Donkey Kong 64). Con prueba; falta volver a jugarlo.
- Comprobado: Release 255/255; Debug 13/13 antes de las portadas y las pruebas de
  la interfaz después. Portadas vistas en la ventana real con sus juegos.
- [ ] Que el usuario use la interfaz con su mando y abra juegos desde ella.

#### Para retomar desde otra app u otra PC (2026-12-24)

- **`main` está al día** (PR #23, 2026-12-24): incluye `gc/indirect` y la interfaz. Para
  seguir: `git switch main && git pull` y una rama nueva desde ahí.
- **No están en Git** y hay que copiarlos aparte: los juegos (`E:\Rom nintendo`) con
  sus partidas al lado (`.sav`, `.eep`, `.sra`, `.fla`, `.mpk`, `.ssN`, `.card.raw`), las ROM
  de prueba (`roms/`, `testdata/`) y los ajustes (`%APPDATA%/ezyemu`). La carpeta `build/`
  no se copia: se compila de nuevo en cada PC.
- `ezyemu.exe` necesita Windows x64 y Visual C++ Redistributable 2015-2022 (x64);
  para GameCube, una gráfica con Direct3D 11.
- Las velocidades anotadas son de un i7-4790 con una RX 570 y 16 GB.
- **Release:** antes de fiarse de pruebas o medidas, borrar los `.iobj` y `.ipdb` y compilar
  con `_LINK_=/LTCG` (en Git Bash, `-LTCG`): el enlace incremental ha dado binarios malos.
- Probar la interfaz escribe en los ajustes reales del usuario
  (`%APPDATA%/ezyemu/interface.txt`): dejarlos como estaban.

### 2026-12-24 (tarde) — Los 19 juegos probados desde la interfaz

Con un mando virtual (`ezyemu --ui-script <órdenes> <carpeta>`, en `app_script.cpp`): pasa por el
mismo camino que un mando real, con ventana oculta, sin altavoces y con su propia carpeta de
ajustes. Las órdenes se leen de un archivo que puede ir creciendo (`press A`, `wait 60`, `focus
Mario`, `shot x.png`, `state`, `unplug`, `quit`…) y el juego espera cuando no quedan. Usar copias
o enlaces de los juegos, para no tocar las partidas del usuario.

**Fallos encontrados y arreglados**
- **Ocarina of Time se colgaba al abrir una partida recién creada.** Protección del juego: su
  arranque del RSP lee las vueltas que contó el IPL3 del CIC 6105 mientras se carga 1 MB, y si no
  son las de una consola escribe sobre su propio código al azar. Faltaban 14 ciclos por página y
  28 por cada 128 bytes en el DMA del PI, y leer el semáforo son 3 ciclos del RSP, no 9 de CPU.
- **Spider-Man (N64) oscuro:** imagen entrelazada. Por debajo del 100 % corren dos campos por
  imagen y solo se tomaba uno, siempre la misma mitad de las líneas.
- **Silencios de Game Boy:** números minúsculos (denormales) en el estirado del sonido gastaban
  casi un núcleo entero.

**Resultado** (velocidad en esta PC; el sonido se midió, no se escuchó)
| Juego | Hasta dónde | Velocidad |
|---|---|---|
| Pokémon Silver, Emerald, Ultra Violet | andando; guardar, salir, abrir y continuar | 100 % |
| Minish Cap, Metroid Fusion | andando; huecos de la interfaz | 100 % |
| Mario Kart 64 | carrera; guardar y cargar en hueco | 64-90 % |
| Super Mario 64 | jardín del castillo; hueco | 43-50 % |
| Star Fox 64 | vuelo de entrada a Corneria | 25-50 % |
| Ocarina of Time | escena de Navi, sin colgarse | 25-60 % |
| Donkey Kong 64 | partida nueva y entrada a la isla | 16-65 % |
| Spider-Man | primer nivel | 30-40 % |
| GoldenEye 007 | dentro de la primera misión | 7-9 % |
| Mario Kart: Double Dash!! | carrera | 100 % |
| Luigi's Mansion, Twilight Princess | jugando / partida creada e intro | 92-100 % |
| Dave Mirra BMX 2 | parque, terminar y volver a empezar | 75 % en menús, 100 % jugando |
| Super Mario Sunshine | partida creada, escena de llegada | 89-100 % |
| Smash Bros. Melee | combate en Mute City | 35-55 %; menús 40-100 % |
| Spider-Man 2 | ciudad; guardar, salir y continuar | 37-54 % |

Interfaz: moverse, buscar, ajustes, pausa, huecos, desconectar y reconectar el mando, salir, e
icono en la barra. Comprobado: Release 255/255, Debug 13/13.

**Pendiente**
- [x] **Velocidad de N64** (hecho esa noche: ver la sección siguiente).
- [x] (hecho) Melee: cada pantalla empieza al 40-50 % y sube hasta el 100 % en unos segundos; el combate en
      Mute City no subió en 40 s. La CPU y la gráfica no están llenas: parece un solo hilo.
- [x] (hecho) Puntos de color en los bordes (Mario 64, Star Fox). Descartado: corregir el color al primer
      punto cubierto, como la Z (`rgba_correct` de angrylion), apenas cambia nada.
- [x] (en parte) Velocidad de Spider-Man 2 en la ciudad y de Sunshine en Ciudad Delfino (no se llegó).
- [x] (en parte) Sin probar: guardar en una sala de Metroid Fusion, en el menú de Minish Cap, en Luigi's
      Mansion y dentro de los juegos de N64; «Modo rápido de N64»; F5; Double Dash en otros circuitos.
- [ ] **Solo puede hacerlo el usuario:** escuchar el sonido y sentir el control con su mando.

### 2026-12-24 (noche) — Velocidad, imagen, vibración y pruebas (rama `perf/n64-gc`)

**Velocidad en esta PC, dentro de la interfaz** (GameCube a 3x)
| Juego | Antes | Ahora |
|---|---|---|
| Mario 64, Star Fox 64, Ocarina, Donkey Kong 64, Spider-Man, Mario Kart 64 | 16-90 % | 99-100 % |
| GoldenEye 007 | 7-9 % | 95-97 % |
| Smash Bros. Melee, combate | 35-55 % | 98-100 % |
| Spider-Man 2, ciudad | 37-54 % | 59-83 % |

**Qué lo frenaba** (por si vuelve a pasar en otro juego)
- **Ritmo de la ventana:** `GameSession::run` perdonaba el retraso de cada campo pesado y esperaba
  en el ligero siguiente. Ahora conserva hasta 4 campos de retraso.
- **N64:** acceso a memoria por TLB fuera del JIT, la CPU a la par del RSP instrucción a
  instrucción (`set_cpu_lead(1000)`), vector del RSP sin SSE, coma flotante sin JIT
  (`vr4300_jit_fpu.cpp`), esperas del RSP al RDP (`WaitLoop`) y píxeles canal a canal
  (`rdp_pixel.cpp`). Las versiones simples siguen como referencia de las pruebas.
- **Gekko:** un bloque con una sola instrucción de FPU se rechazaba entero si el sistema tenía la
  FPU apagada en ese hilo. Ahora se parte antes (`kSplit`).
- **Texturas:** una que cambia en cada imagen se comparaba con cientos de versiones viejas.
- **FIFO con punto de parada** (Spider-Man 2): lo leía el hilo de la CPU. Ahora el suyo.
- **Copias del EFB:** varias que forman una textura o un mipmap se quedan en la gráfica.
- Para medir: `ezy_gc_runner --sample x.csv --speed-every 300 --shader-cache f` y `--show`. El
  medidor (`tools/common/sampler`) sirve para todos los hilos.

**Imagen**
- N64: los puntos en las juntas eran dos errores del RDP (cobertura por alfa y mezclar con lo que
  está claramente detrás), y la línea brillante del borde, uno del suavizado del VI.
- Twilight Princess: el Gekko ya lee y escribe el EFB (0x08000000), así que hay brillo del sol.

**Vibración:** N64 (Rumble Pak), GameCube y MBC5. En N64 el mando lleva el Rumble Pak salvo si el
juego puede no tener otro sitio donde guardar, no vibra o ya guardó en el Controller Pak.
Ajustes → Mando → Vibración. Comprobado con el mando virtual en Star Fox 64 y Melee.

**Probado:** vuelo jugable de Star Fox 64; guardar y continuar en Minish Cap; la partida de Ocarina
y la de Donkey Kong 64 siguen tras cerrar; «Modo rápido de N64» en 5 juegos; reiniciar en N64, GB,
GBA y GameCube (desde la pausa); Double Dash en Mushroom Bridge y Sherbet Land. Release 255/255, Debug 13/13.

**Pendiente**
- [x] Spider-Man 2 en la ciudad (hecho el 2026-12-25: ver la sección siguiente).
- [x] Sunshine en Ciudad Delfino (hecho el 2026-12-25: ver la sección «Mario Sunshine en Ciudad Delfino»).
- [ ] Sin probar: sala de guardado de Metroid Fusion, guardar en Luigi's Mansion, una copa entera
      de Double Dash, guardar tras conseguir una estrella en Mario 64 o acabar misión en GoldenEye.
- [ ] El vídeo de entrada de Double Dash va al 80-85 %.
- [ ] **Solo puede hacerlo el usuario:** escuchar el sonido, y sentir los botones y la vibración.

### 2026-12-25 — Spider-Man 2 en la ciudad (rama `perf/spider-man-2`)

Campos por segundo sin ventana, a 3x (60 = 100 %), con el mismo guion de botones:
| Sitio | Antes | Ahora |
|---|---|---|
| Azotea, quieto | 52-58 | 63-70 |
| Corriendo y saltando | 50-52 | 56-65 |
| El peor tramo del recorrido, balanceándose | 40-42 | 57-58 |

**Qué lo frenaba**
- **Una sola página de MEM1:** tres copias diminutas del EFB junto a datos que la CPU usa sin parar.
  Unos 80 fallos de página por campo y, cada pocos campos, 5 ms esperando a la gráfica. Ahora
  `DeferredCopies` aprende esas páginas y deja de protegerlas (copias «loose»). Es inexacto si el
  juego lee esos bytes antes de que lleguen; no se hace en páginas donde ya los tocó. En Double Dash
  también bajan los fallos, de 265.000 a 38.000.
- **¿Queda sitio en el FIFO?** Lo pregunta unas 200 veces por campo y la primera esperaba a toda la
  imagen. El puntero de lectura y la distancia dicen ahora por dónde va el hilo (`read_meanwhile`).
- **Interrupción del token:** contestarla también esperaba a toda la imagen.
- **JIT:** `mftb` (4.000 por campo, exacto dentro de la cadena), `psq_lx/stx`, `addme`, `subfme` y
  todas las operaciones de CR son nativas; `psq_st` es rápido en cualquier redondeo (el juego trunca).

Comprobado: Release 255/255, Debug 13/13. Mismas imágenes y velocidad igual o mejor en Double Dash,
Melee, Sunshine y Luigi's Mansion. Twilight Princess y Dave Mirra solo llegaron a sus menús.

**Pendiente**
- [x] Que el usuario lo juegue con su mando: se ve bien, pero con pausas cortas y lentitud al pelear y
      al columpiarse (ver la sección siguiente).
- [ ] Si algo baja del 100 %, lo siguiente es el código nativo del Gekko (la mitad del tiempo) y las
      lecturas del CP, que aún salen al intérprete.
- Para repetirlo: el guion está en `build/sm2` (`run.sh`, `move.txt`; no está en Git).

### 2026-12-25 (noche) — Pausas y lentitud en Spider-Man 2 (rama `perf/spider-man-2-stutter`)

El usuario jugó 14 minutos. Los promedios de 300 campos escondían las pausas: `ezy_gc_runner
--field-log x.csv` escribe ahora qué pasó en cada campo.

**Causas y arreglos**
- **Efectos nuevos (la principal):** compilar cada shader paraba el dibujo unos 25 ms, a veces tres
  seguidos (96 ms). Ahora uno general (`generate_general_shader`) dibuja cualquiera al momento, con
  los mismos píxeles, mientras el suyo se compila en otro hilo (`ShaderCompiler`). El general cuesta
  6-10 veces más a la gráfica: la primera versión, con tablas por píxel, costaba 70 y no servía. La
  primera vez que se abre un juego se espera cerca de 1 s a que se compile.
- **Disco:** `Di` leía la imagen en el hilo de la CPU. E: es un disco duro mecánico: 7 ms por lectura y
  hasta 23. Ahora lee un hilo aparte y `Disc::warm()` pasa el juego a la memoria de Windows sin estorbar.
  Para medir en frío hay que vaciarla antes (abrir el archivo con FILE_FLAG_NO_BUFFERING).
- **CPU (el límite, 97 % ocupada):** `ps_sum0/1`, `ps_sel`, `fsel`, `ps_div`, `fdiv(s)` y `frsp` son
  nativas, y las transferencias por GQR ya no descifran la instrucción en cada llamada.

| Recorrido por la ciudad, a 3x (60 = 100 %) | Antes | Ahora |
|---|---|---|
| Velocidad media | 68 | 74 |
| Campos con la imagen retrasada, de 2.100 | 176-199 | 58-64 |
| Peor pausa al preparar efectos | 96 ms | ninguna |

Comprobado: Release 255/255, Debug 13/13. Melee, Double Dash, Sunshine, Luigi's Mansion, Twilight
Princess y Dave Mirra: mismas imágenes y en general más rápidos (el vídeo de Double Dash, de 48 a 55).
En la ventana, 100 % en la azotea con el disco sin leer.

**Pendiente**
- [ ] Que el usuario pruebe una pelea: no se reprodujo ninguna con el guion.
- [x] Al entrar por primera vez en una zona el JIT traduce hasta 550 bloques de golpe (24 ms) (hecho el 2026-12-26).
- [ ] Ideas del usuario para más adelante: texturas en alta definición (edificios más realistas) y mods.
      Hoy no hay nada de eso; el sitio sería `TextureCache`, por hash de la textura.

### 2026-12-25 (noche) — Mario Sunshine en Ciudad Delfino (rama `perf/sunshine-delfino`)

La partida del usuario ya empieza en la plaza: no hay que jugar el primer nivel. Los guiones están
en `build/sms` (`run.sh`, `start.press`, `move.press`; no están en Git) y usan una copia de su tarjeta.

| Campos por segundo a 3x, sin ventana (60 = 100 %) | Antes | Ahora |
|---|---|---|
| Sunshine, plaza, media | 68,6 | 74,3 |
| Sunshine, plaza, el peor tramo | 62 | 72 |
| Spider-Man 2, ciudad, media | 73,2 | 75,0 |

**Qué lo frenaba:** la CPU esperaba a los hilos de gráficos un 21 % del tiempo. El juego manda casi
todo el cuadro al final, y las esperas se mudaban de sitio al quitar solo una. Hicieron falta todas:
- **Avisos del PE:** la interrupción de un token (0x48) o de «dibujado» (0x45) llega cuando el hilo pasa
  por ella, como en la consola, y un token simple (0x47) no detiene a nadie. La CPU calcula ya el cuadro
  siguiente. Una copia del EFB (0x52) sí se sigue esperando.
- **Punteros del CP:** leerlos ya no espera a que se carguen los vértices, salvo que el juego repita la
  pregunta sin haber escrito nada.
- **Ayudar en vez de dormir:** quien espera en `DrawQueue::wait_loaded()` prepara lotes. Un tercer hilo de
  vértices daba lo mismo en Sunshine, pero quitaba un 8 % a Spider-Man 2 (4 núcleos ya llenos).

Los avisos llegan ahora en otro momento, así que Luigi's Mansion y Sunshine van unos cuadros desfasados
respecto a antes en la misma prueba; las imágenes son correctas. El resto, iguales.

Comprobado: Release 255/255, Debug 13/13; Melee, Double Dash, Luigi's Mansion, Twilight Princess, Dave
Mirra y Spider-Man 2 sin perder velocidad. **Al medir:** `--field-log` espera a la gráfica en cada campo y
frena; para comparar velocidades, sin él y alternando las versiones.

**Pendiente**, por orden
- [ ] Que el usuario juegue en Ciudad Delfino y una pelea de Spider-Man 2, en la ventana y con su mando.
- [ ] Double Dash: una copa entera (el vídeo de entrada, hecho el 2026-12-26: ver la sección siguiente).
- [ ] Guardar en Metroid Fusion y Luigi's Mansion, tras una estrella en Mario 64 y al acabar una misión en
      GoldenEye.
- [x] Tirones de unos 20 ms al entrar por primera vez en una zona (hecho el 2026-12-26).
- [x] Texturas en alta definición (hecho el 2026-12-26).
- `mac/frontend`: un cambio sin unir, en espera (el usuario dijo que por ahora no).

### 2026-12-26 — Tirones, guardados, juegos justos y texturas HD (rama `perf/stutter-saves-textures`)

El usuario pidió los cuatro puntos de una vez y dejó Wii para el día siguiente.

**Dos fallos de Luigi's Mansion que ya estaban en `main`** (salieron al probar los guardados)
- **No arrancaba 1 de cada 12 veces** (pantalla negra). Venía de «Mario Sunshine en Ciudad Delfino»: los avisos
  del PE llegan cuando el hilo gráfico pasa por ellos. (a) Dos «dibujado» antes de contestar el primero se
  juntaban en un aviso: ahora hay uno por cada uno. (b) El aviso podía llegar mucho más tarde que en la consola
  (al compilar un shader) y pillar al juego a mitad de otra orden: ahora tiene un plazo en ciclos, 12 por byte
  enviado (`GxFifo::owe`). 135 arranques en frío sin un fallo.
- **Se congelaba al saltar la primera escena con A.** Los bordes sin proteger de una copia del EFB se escriben
  unos campos después, salvo los bytes que el juego cambió; escribir el mismo valor parecía no haber escrito.
  Ahora, si cambió uno, no se toca ninguno (`DeferredCopies::reused`).

**Tirones al entrar en zonas nuevas**
- `GekkoJit::prepare()` traduce código en el tiempo que sobra antes de cada campo: primero lo que se usó en otras
  sesiones (`gc-code/<id>.bin` en la carpeta de ezyemu) y luego adonde lleva lo ya traducido.
- Spider-Man 2, entrada a la ciudad, a velocidad de consola: el peor campo traducía 68 ms; ahora 4,7 la primera vez
  y 0,7 la segunda. Campos con más de 16,7 ms de retraso en la ciudad: de 48 a 4 y a 1.
- Para medirlo: `ezy_gc_runner --pace --field-log x.csv --code-cache f` (`--no-prepare` para comparar).

**Juegos justos** (campos por segundo sin ventana; 60 = 100 %)
| | Antes | Ahora |
|---|---|---|
| Melee, combate | 52-59 | 89-95 |
| Double Dash, vídeo de entrada | 57-59 | 63-65 |
| GoldenEye, con la imagen | 59 | 65 |

- **Melee** espera el cuadro siguiente en un bucle que pasa por varias funciones. `GameCube::prove_idle()` ejecuta una
  vuelta vigilada en el intérprete; si deja registros y memoria igual y no preguntó nada a un dispositivo ni al
  reloj, se saltan las demás hasta el evento siguiente. Vale para cualquier juego; imágenes idénticas.
- **Double Dash:** `psq_l`/`psq_st` de enteros por un camino corto y el DMA de la caché bloqueada de una vez.
- **N64, todos:** el filtro del VI va en tres hilos (`RowPool`) y enseñar un cuadro ya no espera a que el RDP acabe el
  siguiente. En la ventana, GoldenEye pasa del 93-96 % al 97-99 %.
- `ezy_gc_runner --sample x.csv --sample-guest` da el tiempo por bloque del juego.

**Texturas HD** en el formato de los paquetes de Dolphin (`gx/texture_pack.*`)
- Carpeta: `textures/<código del juego>` (o sus tres primeras letras) en la carpeta de ezyemu. Ajustes > Imagen tiene el
  interruptor y un botón que la abre; en los ajustes propios de un juego, abre la suya.
- `.png` y `.dds` (BC1, BC2, BC3, BC7 o sin comprimir). Los leen dos hilos y mientras tanto se ve la textura del juego.
  Ocupan como mucho la mitad de la memoria de la gráfica. Mejor `.dds`: cabe cuatro veces más.
- Los nombres coinciden con los de dos paquetes públicos (Luigi's Mansion y Twilight Princess, solo comparando la lista
  de archivos). No se ha descargado ningún paquete: se probó con uno hecho a partir de las propias texturas del juego.
- `ezy_gc_runner --dump-textures <carpeta>` las escribe con su nombre; `--texture-pack <carpeta>` usa un paquete.

**Guardados comprobados** (copias de los juegos, con el mando virtual)
- Metroid Fusion: en la sala de guardado, cerrar, abrir y ver la partida.
- GoldenEye: al terminar una misión (abortada) se escribe y sigue tras cerrar. Mario 64: lo que guarda su menú sigue
  tras cerrar; es la misma memoria que usa una estrella, pero no se consiguió ninguna.
- Luigi's Mansion: se jugó hasta la galería del profesor sin llegar a que ofreciera guardar.

**Pendiente**
- [ ] Que el usuario juegue Spider-Man 2 (una pelea), Ciudad Delfino y Luigi's Mansion con su mando.
- [ ] Que baje un paquete de texturas real y lo pruebe (Spider-Man 2 es `GK2E52`).
- [ ] Guardar en Luigi's Mansion; una estrella en Mario 64. La copa de Double Dash, hecha el 2026-12-31.
- [ ] Texturas HD en N64: antes habría que dibujarlo en la gráfica.
- `mac/frontend` queda en espera: el usuario dijo que por ahora no (2026-12-26).

### 2026-12-26 (tarde) — Wii: tres juegos en marcha (rama `wii/base`)

El usuario bajó cuatro juegos de Wii y pidió probarlos, con el 80 % de velocidad como mínimo y 60 cuadros si se puede.

**Resultado** (en la ventana, a 3x y en pantalla ancha, con el mando virtual; el sonido se midió, no se escuchó)
| Juego | Hasta dónde | Velocidad |
|---|---|---|
| New Super Mario Bros. Wii | mapa y nivel 1-1; la partida sigue tras cerrar | 100 % |
| Mario Kart Wii | licencia nueva y carrera en el Circuito Luigi, 12 corredores | 95-101 %, media 99 % |
| Super Mario Galaxy | Festival de las Estrellas: andar, saltar, girar, apuntar; la partida sigue tras cerrar | 99-100 % |
| Kirby's Return to Dream Land | **no abre:** es un `.wbfs` cifrado y falta la clave del usuario | — |

Los tres primeros son imágenes NKit, que traen los datos ya descifrados: no necesitan clave.

**Cómo está hecho** (`src/core/gc/wii`; la máquina es la misma `GameCube`, que mira si el disco es de Wii)
- **Memoria:** un solo bloque en direcciones físicas, de 0 al final de MEM2 (0x14000000), con un hueco que nadie alcanza
  (`is_ram()` en `gekko_ops.hpp`). Así la gráfica, el sonido y el JIT sirven igual. La CPU va a 729 MHz: el planificador
  sigue contando a 486 y `GameCube::retire()` convierte. BAT 4-7: `GekkoState::code_ram`/`data_ram`.
- **Arranque** (`wii_boot`): corre el apploader del disco en la CPU emulada.
- **Hollywood e IOS** (`hollywood`, `ios`, `nand`): disco, títulos, archivos en una carpeta (`%APPDATA%/ezyemu/wii`, la
  misma para todos los juegos), SYSCONF, setting.txt y los archivos de WiiConnect24, vacíos: Mario Kart Wii dice que la
  memoria está dañada si faltan.
- **Mando** (`bluetooth`, `wiimote`): el protocolo entero hasta el mando, con Nunchuk y su cifrado.
- **Sonido:** AX de Wii (`dsp_ax_wii`) y las versiones de Wii de JAudio (`dsp_zelda`).
- **Disco:** ISO, WBFS y cifrado AES. La clave común **no está en el repositorio ni debe estarlo**: el programa lee
  `common-key.bin` (16 bytes o 32 dígitos hexadecimales) de la carpeta del juego o de la de encima. Probado solo con
  discos sintéticos.
- **Velocidad:** el bucle de espera del sistema de Wii usa `cmpwi` y no se saltaba (de 50 a 1000 campos/s en los menús);
  de dos copias en una dirección se usa la nueva; las copias a un trozo de una textura se dibujan encima en la gráfica
  (`DeferredCopies::overlay`); y las páginas muy usadas dejan de protegerse (`allow_late`, solo en Wii). El nivel 1-1
  pasó de 37 a 105 campos/s en el runner.
- **Interfaz:** Ajustes > Imagen > «Mando de Wii» (automático, de lado, con Nunchuk, de GameCube) y «Pantalla ancha de
  Wii». Con Nunchuk, el stick derecho o el ratón mueven el puntero; X o RB agitan; LT es Z y LB es C.
- `ezy_gc_runner`: `--remote`, `--nunchuk`, `--nand` y `--console` (lo que el juego escribe para sus programadores).

**GameCube no cambia:** siete juegos comparados con la versión anterior, imágenes idénticas y la misma velocidad.

**Pendiente**
- [ ] Que el usuario ponga su `common-key.bin` en `E:\Rom nintendo\WII` (o una copia NKit) para probar Kirby.
- [ ] Que juegue los tres con su mando de Xbox: solo se han visto los primeros minutos de cada uno.
- [ ] Lo que falta del mando: no hay Motion Plus, mando clásico, segundo jugador, botón HOME ni altavoz. Inclinarlo:
      ver 2026-12-31.
- [ ] Discos europeos (PAL), juegos en línea y los que cambian de microcódigo del DSP a mitad.
- [ ] En Wii no hay huecos de guardado, como en GameCube: se guarda dentro del juego.
- Se borraron 19 comprimidos de juegos ya probados (4,4 GB), a petición del usuario, tras comprobar el CRC de cada uno.

### 2026-12-31 — El celular como volante de Wii (rama `wii/phone`, prueba)

El mando de Xbox no tiene sensores de movimiento. El usuario propuso usar su celular (Android, con depuración inalámbrica).

**Cómo está hecho** (instrucciones: `tools/phone_remote/README.md`)
- Página en Chrome del celular → `server.py` (solo en localhost, por `adb reverse`) → UDP en 127.0.0.1:26761 →
  `src/frontend/phone_remote`. Tiene que ser `localhost`: Chrome no da el movimiento a otra dirección `http://`.
- Con «Mando de Wii» en Automático, el celular se detecta solo, también con el juego abierto (`takes_phone()`): en los juegos
  de lado se suma al mando de Xbox, y en los de mando de GameCube (Mario Kart Wii) es el mando de Wii, a la vez que el otro.
  En los de Nunchuk no: ahí hay que elegir «Celular» (`WiiPad::Phone`). Al principio solo valía eligiéndolo, y el usuario
  jugó sin que lo detectara.
- `server.py` hace el `adb reverse` y lo repite si el celular se desconecta y vuelve. La página no manda nada hasta tocarla.
- `ezy_gc_runner --remote campo:tN`: volante girado N grados a la derecha (a la izquierda, 360 - N).

**Comprobado con un celular simulado:** Mario Kart Wii entero con el mando de lado, desde los menús; a la derecha dobla a la
derecha y a la izquierda, a la izquierda. En la aplicación, 95-104 % de velocidad en la carrera, y con vibración. Ida y vuelta entre el servidor y el juego: 10 ms de mediana, 18 ms el 95 % (sin Wi-Fi).

**Medido con el celular real, por cable USB** (Samsung A56, arranque y título de Mario Kart Wii): 60 lecturas por segundo,
ida y vuelta entre la página y el juego de 19-21 ms de mediana (a ratos 35 ms). La página se ve bien en su pantalla.

**Corregido de paso:** en modo «De lado», la palanca derecha del mando de Xbox inclinaba al revés.

**Pendiente**
- [ ] Jugar una carrera con el celular: comprobar el lado del giro, la sensibilidad y la vibración en el teléfono real.
      El botón A tampoco se ha probado en el teléfono real: el cable USB se cortaba.
- [ ] Conectarlo sin cable. La PC (cable de red, sin Wi-Fi ni Bluetooth) y el celular (Wi-Fi) llegan los dos al mismo router,
      pero ninguno contesta al otro ni por ARP: parece aislamiento de clientes en el router, sin confirmar en su
      configuración. El cable USB se corta a menudo: probar otro cable o puerto.
- [ ] Tirones sueltos de 75-110 ms en una de las dos pruebas por cable: causa sin buscar.
- [ ] Si se siente bien: una app Android propia, por Wi-Fi y sin depuración. La parte del emulador sirve igual.
- [ ] Super Mario Galaxy: inclinar en la mantarraya y la bola (con Nunchuk no hay forma; idea: R3 cambia la palanca derecha
      entre apuntar e inclinar, o el celular).
- [ ] Plataformas que se inclinan de New Super Mario Bros. Wii: sin probar en un nivel.

### 2026-12-31 (noche) — Wii a fondo, guardados, Spider-Man 2 y texturas (rama `play/deep-test`)

El usuario pidió cuatro puntos en orden, cada uno con autocrítica. Se jugó en la aplicación con `--ui-script` y órdenes
sobre la marcha: el juego espera cuando no quedan. Las herramientas están en `build/play` (no en Git): `play.py` (órdenes y
capturas), `cup.py` (piloto que sigue el minimapa de Mario Kart), `mrun.sh` (menús de Mario Kart Wii) y `reg.sh`/`cmp.py`
(mismas imágenes con dos versiones). Siempre con enlaces a los discos y carpetas propias, sin tocar las partidas del usuario.

**1. Wii**
- **Guardar, cerrar y continuar:** comprobado en New Super Mario Bros. Wii (guardado rápido), Mario Kart Wii (licencia) y
  Super Mario Galaxy (archivo).
- **Más allá del principio:** Galaxy hasta el primer planeta; tres pistas de la Copa Champiñón y parte de la cuarta; Luigi
  acaba solo el 1-1 de Mario Bros. con la «Super Guide», que es una grabación de botones: prueba de que la emulación es exacta.
- **Fecha:** los juegos creían estar en enero de 2000. `GameCube::set_clock()` pone la hora de la PC en la base de tiempos
  (solo en la aplicación; `ezy_gc_runner` sigue siendo repetible). Vale también para GameCube.
- **Menús lentos de Mario Kart Wii** (46-49 %): son vídeos THP, que gastaban la mitad del procesador.
  - `gekko/thp.*`: los bucles de la biblioteca de Nintendo (transformada y códigos Huffman de la luminancia) se reconocen por
    un hash y se hacen en C++, con las mismas operaciones y redondeos. Comparados con el código del juego: idénticos, también
    en instrucciones contadas. Galaxy lleva el mismo código; los de GameCube, otro más viejo (sin hacer).
  - La aritmética doble (`ps_*`) se queda en registros del PC como simples dentro de un bloque (`x64_backend.cpp`, `pair()`);
    la memoria del juego está siempre al día y lo que no es exactamente un simple va como NaN al camino lento.

| Campos por segundo sin ventana (60 = 100 %) | Antes | Ahora |
|---|---|---|
| Mario Kart Wii, menús, los tres peores tramos | 30 / 37 / 43 | 48 / 57 / 64 |
| Spider-Man 2, ciudad a 3x, media | 78-80 | 81-82 |
| Spider-Man 2, campos con retraso de 2.100 | 61 | 30 |

**2. Guardados:** Double Dash, la Copa Champiñón entera con su ceremonia, y una opción que sigue tras cerrar. Luigi's Mansion
se jugó hasta la galería y la sala dorada, sin llegar al primer punto de guardado. En Mario 64 no se consiguió la estrella.

**3. Spider-Man 2:** unos siete minutos de ciudad (balanceo, calle, paredes), 98 % de media en la aplicación con otros juegos a la vez. No salió ninguna pelea.

**4. Texturas HD:** los nombres coinciden con los de dos paquetes reales, comparando solo sus listas de archivos: 348 de
MKWii-Reloaded y 65 del de Sunshine, con lo poco que se vio de cada juego. Probado en Wii con un paquete casero de 2.641
imágenes a 4x. Ahora vale una carpeta con cualquier nombre si dentro hay un `RMC.txt` (como los toma Dolphin).

**Comprobado:** 170 imágenes de siete juegos, idénticas a las de antes.

**Pendiente**
- [ ] Un paquete real (hay que descargarlo; pedir permiso al usuario): MKWii-Reloaded, 1,3 GB.
- [x] Mario Kart Wii: elegir copa iba al 77-80 %; desde el 2027-01-01, al 99-100 % (abajo).
- [ ] THP de GameCube (Double Dash, Melee, Sunshine): otra versión del mismo código, en `thp::loop_at()`.
- [ ] Solo lo puede hacer el usuario: una pelea en Spider-Man 2, guardar en Luigi's Mansion, una estrella en Mario 64.

### 2027-01-01 — Elegir copa en Mario Kart Wii, a toda velocidad (rama `play/deep-test`)

El usuario pidió seguir con la pantalla de copas (77-80 %). Son vídeos THP: casi la mitad del procesador.

| Sin ventana, campos por segundo (60 = 100 %) | Antes | Ahora |
|---|---|---|
| Mario Kart Wii, elegir copa | 48 | 68 |

En la aplicación, a 3x: todos los menús de un jugador, las cuatro copas y el comienzo de una carrera, al 99-101 %.

- Antes solo los bucles más internos eran nativos. Ahora también las cinco funciones enteras (`gekko/thp.cpp`, `thp_transform.cpp`)
  y los bucles que las llaman por cada cuadrito de 16x16 (`gekko/gekko_video.cpp`). Estos paran y siguen en cualquiera de sus 12
  pasos: entre dos eventos de la consola caben solo unas 20.000 instrucciones, unos tres cuadritos.
- Se reconocen por un hash sin las direcciones de las variables, así que valen para cualquier juego con esa biblioteca (Galaxy
  tiene la misma). Si alguien escribe en las páginas de ese código, se vuelve a mirar.
- `thp_transform.cpp` se compila con `/arch:AVX`: mezclar AVX de 256 bits con SSE sin VEX costaba mucho en el i7-4790.
- **Comprobado** con el código del propio juego en el intérprete (prueba local, `build/play/local_thp_test.inc`; necesita un volcado
  con `cups.sh q6 x 3300 --dump-ram build/play/mk.ram`): 800 transformadas, 12.000 bloques y 900 filas (5.610 cuadritos)
  idénticos, también en instrucciones contadas. 198 imágenes de ocho juegos, idénticas a las de antes. 13 de 13 pruebas.
- Herramientas: `build/play/cups.sh` (se queda eligiendo copa) y `prof.py` (resume un `--sample`).
- Sin hacer: los vídeos de GameCube usan otra versión de la biblioteca, que sigue sin versión nativa.

### 2027-01-01 (noche) — Paquete para compartir (rama `tools/package`)

- Lo de `play/deep-test` y `wii/phone` ya está en `main` (PR #31).
- `python tools/package/package.py` hace `build/package/EzyNintendo-<fecha>.zip` (2,6 MB): el programa de Release, las cuatro DLL de
  Visual C++ que usa, `LEEME.txt` y las licencias. Antes hay que compilar Release con el enlace completo.
- **Fallo corregido:** con un nombre de juego fuera del alfabeto de Windows (japonés, por ejemplo) el programa se cerraba al
  guardar un estado, y no abría ese juego desde la línea de órdenes. `ezyemu.manifest` pone UTF-8 en todo el programa.
- **Comprobado** desde el ZIP extraído en una ruta con «ñ» y japonés, sin nada más en el PATH: primera pantalla, jugar y guardar
  en Game Boy, Double Dash y Mario Kart Wii. Las DLL se cargan de su carpeta.
- [ ] Probarlo en otra PC de verdad: esta ya tiene Visual C++ y un solo tipo de gráfica.
- [ ] Los nombres en japonés se ven como «????»: la letra de la interfaz no los tiene.
- [ ] El repositorio no tiene licencia propia: lo decide el usuario.

### 2027-01-01 (noche, después) — Descarga en GitHub

- El ZIP está publicado en GitHub Releases, `v2027.01.01`, con el nombre fijo `EzyNintendo.zip`: así el enlace
  `releases/latest/download/EzyNintendo.zip` de la portada sirve siempre para la versión más nueva.
- `README.md` nuevo, en español: cómo descargarlo, abrirlo y jugar.
- Para publicar otra versión: compilar Release, `python tools/package/package.py`, copiar el ZIP como
  `EzyNintendo.zip` y `gh release create v<fecha> EzyNintendo.zip --latest`.
- [ ] Probarlo en otra PC, con otra tarjeta gráfica.
