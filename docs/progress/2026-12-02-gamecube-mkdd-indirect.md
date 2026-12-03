# GameCube, GX: MKDD con texturas indirectas (registro de progreso)

Registro de la continuación del GX (diseño
`docs/superpowers/specs/2026-12-02-gamecube-gx-indirect-design.md`, plan
`docs/superpowers/plans/2026-12-02-gamecube-gx-indirect.md`). Antes, si se dejaba la pantalla de
título sin pulsar Start, la carrera de demostración se detenía en el campo 4291 con `GxError` en
BP 0x10 (comando indirecto de la etapa TEV 0). Las capturas quedan en `build/gc/indirect/` (fuera
del repositorio).

## Carrera de demostración hasta el campo 5400 (2026-12-02/03)

- Comando (Release, en segundo plano):
  `ezy_gc_runner "<MKDD>.nkit.iso" --gx-warp --fields 5400 --screenshot build/gc/indirect/mkdd.bmp --screenshot-every 150`.
- **Resultado:** sale con código 0, sin `GxError` ni `BackendError`, en los 5400 campos.
  - 5390 de 5400 campos tienen datos en el FIFO, y los 5400 tienen la interrupción del VI.
  - La racha más larga con ambos es la de los campos 3-4280. Los diez campos sin datos del FIFO caen justo antes de la carrera: la carga de la pista.
  - En la carrera el FIFO recibe unas 11.000-12.800 primitivas por campo, frente a unas 300 en la pantalla de título.
- **Qué se ve:**
  - Hasta el campo 4200, la pantalla de título.
  - Desde el campo 4350, la demo en Waluigi Stadium. En el campo 4350 se ven Mario y Luigi en su kart rojo, vistos desde arriba, sobre el suelo de tablero morado y blanco de la salida.
  - En el campo 4500 se ven Lakitu con el semáforo de salida, otros karts en la parrilla (Yoshi, Peach) y el logo de MKDD abajo a la derecha.
  - En el campo 4950 se ven un kart derrapando con nubes de polvo y un caparazón verde.
  - En el campo 5400 se ven la pista de tierra con polvo, las gradas, los carteles de Waluigi/Super Mario y las flechas de curva.
- **No hizo falta nada más que lo indirecto:** entre los campos 4291 y 5400 no apareció ningún otro registro sin implementar.
- **Revisión final:** convirtió en `GxError` el tercer `ASSERT` de Dolphin: una matriz dinámica S o T sin la coordenada de textura de la etapa. Con ese cambio se repitió la corrida de 5400 campos (`run2.log`), con el mismo resultado: código 0 y las mismas cifras de FIFO y VI. MKDD no usa esa combinación.
- **Siguiente parada:** queda sin probar lo que pida MKDD después del campo 5400 o fuera de la demo (menús tras pulsar Start, otras pistas).

## Un error interno del compilador que no era del código (2026-12-02)

- **El fallo:** la compilación Release falló dos veces al enlazar `ezy_gc_tests`, con `C1001` en `dsp_zelda.cpp` y `LNK1000` (generación de código LTCG).
- **La causa:** `main` y la rama, compiladas en un worktree limpio, enlazan bien. El culpable eran los datos incrementales de LTCG de esta carpeta (`ezy_gc_tests.iobj/.ipdb` del 2026-11-24).
- **La solución:** se borraron esos dos archivos, que se regeneran solos. Desde entonces Release compila sin avisos.
- **Si vuelve a pasar,** la solución es la misma: no hay que tocar el código.
