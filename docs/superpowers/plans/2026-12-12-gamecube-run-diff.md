# GameCube Run Comparison Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Encontrar el primer campo con diferencias entre dos corridas de GameCube, incluidos contadores y capturas faltantes.

**Architecture:** Una herramienta de Cargo compara los artefactos que ya genera `ezy_gc_runner`. El runner admite ajustar la frecuencia de los contadores y acotar las capturas a partir de un campo. Una comparación por intervalo verifica que se hayan registrado todos los campos solicitados.

**Tech Stack:** Rust estable con biblioteca estándar, C++20, CMake presets, doctest y PowerShell.

**Spec:** [Contrato de esta implementación](#contrato) y [pendiente de GameCube](../../../pendientes/recordatorios.md#pendientes-al-retomar-gamecube).

## Global Constraints

- Usar los presets existentes para compilar y probar el runner. El comparador se compila con Cargo y funciona sin dependencias externas.
- Usar el mismo disco, backend D3D11, configuración y número de campos para generar ambos lados de una comparación.
- Guardar ejecutables, registros y capturas bajo `build/`. Usar un directorio nuevo para cada corrida. Los tests automatizados usan datos sintéticos o los fixtures existentes.
- La vuelta con mando físico en Peach Beach se valida por separado en `ezyemu`.

## Contrato

- Interfaz: `ezy_gc_run_diff <baseline-dir> <candidate-dir> --stem <name> [--dense FIRST LAST]`. El nombre base se pasa sin extensión. Cada carpeta usa `run.log` y archivos `<name>_<field>.bmp`. El BMP final `<name>.bmp` corresponde al mayor campo del log o de las capturas numeradas de ese lado.
- Los contadores se comparan por el contenido de la línea `field N: instructions …` y los BMP por sus bytes. Se admiten registros UTF-8 con LF o CRLF y BOM opcional. Las líneas de progreso y resumen se omiten, excepto el aviso `Stopped after …` de una corrida detenida, que produce un error de entrada.
- Por defecto se recorren los campos registrados por cualquier lado en orden numérico. Un contador o una captura que figura en un solo lado se reporta como faltante en el otro. Se compara también el BMP final cuando figura en algún lado. El informe identifica el primer campo y todos los tipos de diferencia que tenga, con los lados afectados.
- `--dense FIRST LAST` limita la comparación al intervalo inclusivo y exige contador y BMP numerado en ambos lados para cada campo. Un dato ausente en ambos lados también se reporta. Para cualquier BMP final incluido en el intervalo se aplica el mismo criterio de la comparación por defecto.
- Salida `0` cuando coincide lo solicitado, `1` cuando hay diferencias y `2` para argumentos, datos inválidos o errores de lectura. Una coincidencia en el modo por defecto solo cubre los campos registrados.
- Para generar un intervalo denso, ejecutar el runner con `--fields LAST --stats-every 1 --screenshot race.bmp --screenshot-every 1 --screenshot-from FIRST`. El campo inicial solo acota los BMP periódicos. La fila final de contadores y el BMP final se escriben según las reglas existentes.

## Archivos

| Archivo | Responsabilidad |
| --- | --- |
| `tools/gc_run_diff/Cargo.toml` y `Cargo.lock` | Proyecto Cargo y binario `ezy_gc_run_diff`. |
| `tools/gc_run_diff/src/main.rs` | Argumentos, presentación de resultados y códigos de salida. |
| `tools/gc_run_diff/src/compare.rs` | Lectura de artefactos, recorrido por campo y comparación. |
| `tools/gc_run_diff/tests/cli.rs` | Pruebas del binario con directorios temporales. |
| `tools/gc_runner/main.cpp` | Opciones CLI y captura desde un campo dado. |
| `tests/gc/test_runner.cpp` | Caso de contadores consecutivos sobre el disco sintético existente. |
| `tools/gc_run_diff/README.md` | Uso con corridas archivadas y receta de captura densa en Windows. |

## Review Focus

1. Los campos 60, 120 y 4800 se ordenan como números. La prueba de la tarea 1 cruza un BMP distinto en 120 con contadores distintos en 4800.
2. Una captura o un contador ausente en ambos lados en modo denso se reporta en ese campo. Se prueba en la tarea 1.
3. Un log detenido o con filas duplicadas produce un error con su ruta. Ambos casos se prueban en la tarea 1.
4. Si el último campo también tiene BMP numerado, su BMP final sigue sujeto a comparación. Se prueba con una diferencia únicamente en el archivo final en la tarea 1.
5. El intervalo denso incluye los dos extremos y el último contador aparece una sola vez. Se verifica en la tarea 2 y en la prueba de integración.

---

### Tarea 1. Comparador Rust con soporte para las corridas archivadas

**Interfaces**  
En `compare.rs`, definir `compare_runs(baseline: &Path, candidate: &Path, stem: &str, dense: Option<RangeInclusive<u32>>) -> io::Result<Comparison>`. `Comparison` tiene las variantes `Equal { counter_rows: usize, periodic_bmps: usize, final_bmps: usize }` y `Different { field: u32, details: Vec<String> }`. `details` se ordena por contadores, BMP numerado y BMP final, e incluye las dos filas si difieren los contadores. La CLI convierte el resultado en `ExitCode`.

- [x] Crear el proyecto `ezy_gc_run_diff` con edición 2024 y generar el lockfile con `cargo generate-lockfile --offline --manifest-path tools/gc_run_diff/Cargo.toml`. Usar `--target-dir build/gc-run-diff-target` en todas las compilaciones.
- [x] Escribir las pruebas de CLI invocando `CARGO_BIN_EXE_ezy_gc_run_diff`, con un directorio temporal único por prueba. Usar filas reales del formato `field N: instructions …` y BMP mínimos.

  | Prueba | Aserción |
  | --- | --- |
  | `matches_crlf_and_lf` | Filas de 60 y 120 iguales con LF frente a CRLF/BOM, líneas de progreso diferentes y dos BMP numerados iguales. Salida 0, dos filas y dos BMP comparados. |
  | `reports_earliest_field_numerically` | BMP distinto en 120 y contador distinto en 4800. Salida 1, campo 120 y tipo BMP numerado. |
  | `reports_changed_and_missing_at_same_field` | Campo 60 con contador distinto y BMP numerado ausente en la variante. Salida 1, campo 60, ambas filas y el lado que carece del BMP. Probar también un campo 60 con fila presente en un solo lado. |
  | `checks_final_bmp_independently` | Campo 120 con fila y BMP numerado iguales, BMP final cambiado o ausente solo en la variante. Salida 1, campo 120, tipo BMP final. |
  | `dense_catches_common_gap_and_limits_range` | `--dense 4 6`, diferencia en el campo 3 y fila/BMP ausentes en el 5 de ambos lados. Salida 1, campo 5, ambos tipos faltantes. Al completar el 5, salida 0 y tres filas y tres BMP numerados. |
  | `rejects_bad_input` | Salida 2 con ruta y motivo para un log detenido, un campo duplicado o un log ausente. Una comparación sin ningún BMP disponible en modo por defecto y un intervalo invertido también dan 2. |

- [x] Ejecutar `cargo test --offline --locked --manifest-path tools/gc_run_diff/Cargo.toml --target-dir build/gc-run-diff-target --test cli` y verificar que las pruebas del contrato fallen hasta implementar la CLI.
- [x] Implementar la CLI y `compare_runs`. Indexar filas y rutas por número de campo. Rechazar filas de campo inválidas y duplicados por tipo. Aceptar una carpeta sin BMP si la otra contiene alguno, para poder reportar la ausencia. Comparar BMP de a pares con lecturas binarias acotadas. En modo denso, recorrer el intervalo y buscar cada tipo por campo. En modo por defecto, recorrer la unión numérica.
- [x] Repetir las pruebas y correr la comparación real desde la raíz del repositorio. Debe devolver 0 con 80 filas, 40 BMP periódicos y un BMP final.

  ```powershell
  $runs = 'build/gc/dispatch-events-20261209'
  cargo run --offline --locked --manifest-path tools/gc_run_diff/Cargo.toml --target-dir build/gc-run-diff-target -- "$runs/baseline" "$runs/event-guard" --stem race
  ```

### Tarea 2. Captura por campo en el runner

**Interfaces**  
`--stats-every N` acepta enteros positivos y usa 60 por defecto. `--screenshot-from N` acepta enteros de 1 a `--fields` y requiere `--screenshot-every`, que a su vez requiere `--screenshot`. Cuando se indica, un BMP periódico se guarda si `field >= screenshot_from && field % screenshot_every == 0`. El runner pasa el intervalo de contadores a `run_fields`, que ya escribe la fila final por separado.

- [x] Agregar en `tests/gc/test_runner.cpp` el caso `the runner prints each finished field exactly once`. Con el fixture de disco sintético, `run_fields(*gc, 3, out, 1)` debe emitir en orden exactamente una línea para cada campo 1, 2 y 3.
- [x] Añadir las dos opciones en `tools/gc_runner/main.cpp`, documentarlas en `usage()` junto con `--screenshot-every` y aplicar el filtro a la función existente de captura. Si falla una escritura periódica, conservar el mensaje con la ruta y devolver código 1 aunque el BMP final se escriba.
- [x] Compilar con `cmake --build --preset debug --target ezy_gc_runner ezy_gc_tests` y verificar con `ctest --preset debug -R '^ezy_gc_tests$'`. En esta PC los ejecutables de CMake están en la ruta indicada por `build/default/CMakeCache.txt`.
- [x] Probar el ejecutable con el disco local y `--fields 6 --gx-warp --stats-every 1 --screenshot-every 1 --screenshot-from 4` y una ruta `--screenshot` bajo un directorio nuevo. Debe emitir contadores 1 a 6 una sola vez y guardar los BMP numerados 4, 5 y 6 y el final. Probar que `--stats-every 0`, un inicio mayor que 6 o un inicio sin `--screenshot-every` den 2. Al poner un directorio en la ruta del BMP numerado del campo 4, el runner debe dar 1.
- [x] Documentar en el README un ejemplo completo con PowerShell. Capturar stdout en `run.log` en UTF-8, comprobar inmediatamente la salida del runner y usar un directorio distinto para cada variante.

## Aceptación de extremo a extremo

- [x] Generar dos corridas de seis campos con las opciones de la tarea 2. Compararlas con `--stem race --dense 4 6`. Deben coincidir tres registros, tres BMP periódicos y los dos BMP finales entre sí.
- [x] En una copia de la segunda corrida quitar `race_5.bmp`. La comparación debe devolver 1 e indicar campo 5 y BMP numerado faltante en la variante.
Para investigar una futura discrepancia en Waluigi Stadium, comparar primero los artefactos periódicos y repetir con captura densa solo entre los campos que acoten la diferencia.
