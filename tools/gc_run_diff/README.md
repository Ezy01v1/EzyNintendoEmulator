# Comparar corridas de GameCube

`ezy_gc_run_diff` muestra el primer campo registrado con contadores o capturas diferentes. También indica si falta un dato en alguna corrida. Compara los BMP byte a byte y conserva la captura final como una comprobación adicional.

Cada directorio contiene `run.log` en UTF-8 y los BMP del runner. Para el nombre base `race`, los archivos son `race_120.bmp`, `race_240.bmp`, etcétera, y `race.bmp` como captura final. Ejecuta los comandos desde la raíz del repositorio.

## Corridas archivadas

```powershell
$runs = 'build/gc/dispatch-events-20261209'
cargo run --offline --locked --manifest-path tools/gc_run_diff/Cargo.toml `
  --target-dir build/gc-run-diff-target -- `
  "$runs/baseline" "$runs/event-guard" --stem race
```

El modo por defecto compara los campos registrados en cualquiera de las dos corridas. Los registros de este ejemplo contienen contadores cada 60 campos y capturas cada 120.

## Capturar un tramo campo por campo

Compila `ezy_gc_runner` con `cmake --build --preset release --target ezy_gc_runner`. El ejemplo valida los campos 4 a 6 con dos corridas del mismo binario. Para estudiar un cambio, apunta `$candidateRunner` al binario de la variante y usa el mismo disco, backend y opciones en ambos lados.

```powershell
$baselineRunner = 'build/default/tools/gc_runner/Release/ezy_gc_runner.exe'
$candidateRunner = $baselineRunner
$disc = 'RUTA_AL_DISCO.iso'
$first = 4
$last = 6

function Invoke-GameCubeCapture($runner, $dir) {
    New-Item -ItemType Directory -Path $dir -ErrorAction Stop | Out-Null
    & $runner $disc --gx-warp --fields $last --stats-every 1 `
        --screenshot "$dir/race.bmp" --screenshot-every 1 --screenshot-from $first |
        Out-File -LiteralPath "$dir/run.log" -Encoding utf8 -ErrorAction Stop
    if ($LASTEXITCODE -ne 0) { throw "Falló la corrida $dir con código $LASTEXITCODE" }
}

$baseline = 'build/gc-dense-baseline'
$candidate = 'build/gc-dense-candidate'
Invoke-GameCubeCapture $baselineRunner $baseline
Invoke-GameCubeCapture $candidateRunner $candidate
cargo run --offline --locked --manifest-path tools/gc_run_diff/Cargo.toml `
  --target-dir build/gc-run-diff-target -- `
  $baseline $candidate --stem race --dense $first $last
```

`--screenshot-from` acota las capturas BMP. Los contadores empiezan en el primer campo emulado. `--dense` exige contadores y BMP numerados en ambos lados para cada campo del intervalo solicitado. Cuando se usa un intervalo de captura mayor que uno, la periodicidad sigue alineada con los múltiplos del número de campo.

El comparador devuelve `0` si coincide todo lo solicitado, `1` si encuentra diferencias y `2` si hay un error de argumentos o de entrada.

## Medir los enlaces del JIT en un tramo

El ejemplo `jit_range` lee el registro de `ezy_gc_runner` generado con
`--cpu-jit --dump-end` y capturas periódicas. Resta los contadores de dos
campos con captura. Para medir los campos 4601 a 5250, usa como inicio la
captura del campo 4600, al terminar el calentamiento.

```powershell
cargo run --offline --locked --manifest-path tools/gc_run_diff/Cargo.toml `
  --target-dir build/gc-run-diff-target --example jit_range -- `
  build/gc/gekko-speed/avx49.log 4600 5250
```

Los enlaces `threaded` son el subconjunto de los enlaces nativos que
continúan directamente en x64. El porcentaje se calcula sobre el total
de bloques. Los registros anteriores sin ese contador solo muestran los
totales de bloques y enlaces nativos. La cobertura no mide el tiempo de
ejecución.
