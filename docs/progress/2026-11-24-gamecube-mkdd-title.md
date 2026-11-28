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
